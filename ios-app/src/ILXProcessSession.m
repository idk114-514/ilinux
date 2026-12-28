/*
 * ILXProcessSession.m - Launches bundled `ilinux-ios` over a Darwin PTY using
 * posix_spawn (safe in multi-threaded UIKit apps without fork() pitfalls).
 */
#import "ILXProcessSession.h"
#import "ILXSettings.h"
#import <UIKit/UIKit.h>

#include <mach/mach_time.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

#ifndef POSIX_SPAWN_SETSID
#define POSIX_SPAWN_SETSID 0x0400
#endif

static uint64_t ilx_monotonic_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ns = (mach_absolute_time() / tb.denom) * tb.numer
                + ((mach_absolute_time() % tb.denom) * tb.numer) / tb.denom;
    return ns / 1000ULL;
}

static uint64_t g_kmsg_seq = 0;

static void ilx_kmsg_append(NSString *rootfs, unsigned pri, NSString *msg) {
    if (!rootfs.length || !msg.length) return;
    NSString *path = [rootfs stringByAppendingPathComponent:@"tmp/.ilx-kmsg"];
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    /* Keep ring buffer bounded (~64 KB) */
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 65536) {
        (void)ftruncate(fd, 0);
    }
    uint64_t seq = __sync_fetch_and_add(&g_kmsg_seq, 1);
    uint64_t ts  = ilx_monotonic_us();
    NSString *line = [NSString stringWithFormat:@"%u,%llu,%llu,-;%@\n",
                      pri, (unsigned long long)seq, (unsigned long long)ts, msg];
    NSData *d = [line dataUsingEncoding:NSUTF8StringEncoding];
    if (d.length > 0) (void)write(fd, d.bytes, d.length);
    close(fd);
}

static uint64_t ilx_pid_phys_footprint(pid_t pid) {
    typedef int (*ppr_fn)(int, int, rusage_info_t *);
    static ppr_fn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        fn = (ppr_fn)dlsym(RTLD_DEFAULT, "proc_pid_rusage");
    });
    if (fn) {
        struct rusage_info_v2 ri;
        memset(&ri, 0, sizeof ri);
        if (fn((int)pid, RUSAGE_INFO_V2, (rusage_info_t *)&ri) == 0)
            return ri.ri_phys_footprint;
    }
    return 0;
}

static void ilx_pid_guest_comm(pid_t pid, char *out, size_t cap) {
    snprintf(out, cap, "ilinux-ios");
    size_t sz = 64 * 1024;
    char *buf = (char *)calloc(1, sz);
    if (!buf) return;
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, (int)pid };
    if (sysctl(mib, 3, buf, &sz, NULL, 0) == 0 && sz > sizeof(int)) {
        int argc = 0;
        memcpy(&argc, buf, sizeof(int));
        char *p = buf + sizeof(int);
        char *end = buf + sz;
        /* skip exec_path */
        while (p < end && *p) p++;
        while (p < end && !*p) p++;
        /* argv[0] = ilinux-ios, argv[1] = guest executable */
        if (argc >= 2 && p < end) {
            while (p < end && *p) p++;
            if (p < end) p++;
            if (p < end && *p) {
                const char *sl = strrchr(p, '/');
                snprintf(out, cap, "%s", sl ? sl + 1 : p);
            }
        }
    }
    free(buf);
}

static int ilx_read_oom_adj(NSString *rootfs, pid_t pid) {
    if (!rootfs.length) return 0;
    char sbuf[64];
    NSString *p1 = [rootfs stringByAppendingPathComponent:[NSString stringWithFormat:@"tmp/.ilx-oom-%d", (int)pid]];
    int fd = open(p1.fileSystemRepresentation, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, sbuf, sizeof sbuf - 1);
        close(fd);
        if (n > 0) {
            sbuf[n] = 0;
            long v = strtol(sbuf, NULL, 10);
            if (v < -1000) v = -1000;
            if (v >  1000) v =  1000;
            return (int)v;
        }
    }
    NSString *p2 = [rootfs stringByAppendingPathComponent:[NSString stringWithFormat:@"tmp/.ilx-oom-adj-%d", (int)pid]];
    fd = open(p2.fileSystemRepresentation, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, sbuf, sizeof sbuf - 1);
        close(fd);
        if (n > 0) {
            sbuf[n] = 0;
            long v = strtol(sbuf, NULL, 10);
            if (v <= -17) return -1000;
            long adj = (v * 1000) / 17;
            if (adj < -1000) adj = -1000;
            if (adj >  1000) adj =  1000;
            return (int)adj;
        }
    }
    return 0;
}

@interface ILXProcessSession ()
@property (nonatomic, assign) int masterFd;
@property (nonatomic, assign) pid_t childPid;
@property (nonatomic, assign, getter=isRunning) BOOL running;
@property (nonatomic, strong, nullable) dispatch_source_t readSource;
@property (nonatomic, strong, nullable) dispatch_source_t procSource;
@property (nonatomic, strong) dispatch_queue_t ioQueue;
@property (nonatomic, strong) dispatch_queue_t oomQueue;
@property (nonatomic, strong, nullable) dispatch_source_t oomTimer;
@property (nonatomic, strong, nullable) dispatch_source_t memPressureSource;
@property (nonatomic, assign) CFAbsoluteTime lastOomKillTime;
@end

@implementation ILXProcessSession

- (instancetype)init {
    self = [super init];
    if (self) {
        _masterFd = -1;
        _childPid = -1;
        _protectedDisplayPid = -1;
        _ioQueue = dispatch_queue_create("com.ilinux.ios.pty", DISPATCH_QUEUE_SERIAL);
        _oomQueue = dispatch_queue_create("com.ilinux.ios.oom", DISPATCH_QUEUE_SERIAL);
        _rootfsPath = [[self class] defaultRootfsPath];
        _shellPath = @"/bin/sh";
        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(onMemoryWarningNotification:)
                                                     name:UIApplicationDidReceiveMemoryWarningNotification
                                                   object:nil];
    }
    return self;
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [self stopOomMonitor];
    [self stop];
}

+ (NSString *)bundledHelperPath {
    NSString *bundle = [[NSBundle mainBundle] bundlePath];
    return [bundle stringByAppendingPathComponent:@"ilinux-ios"];
}

+ (NSString *)bundledGuestLibsPath {
    NSString *bundle = [[NSBundle mainBundle] bundlePath];
    return [bundle stringByAppendingPathComponent:@"guest-libs"];
}

+ (nullable NSString *)bundledMoltenVKPath {
    NSString *bundle = [[NSBundle mainBundle] bundlePath];
    NSArray<NSString *> *cands = @[
        [bundle stringByAppendingPathComponent:@"Frameworks/MoltenVK.framework/MoltenVK"],
        [bundle stringByAppendingPathComponent:@"MoltenVK.framework/MoltenVK"],
        [bundle stringByAppendingPathComponent:@"libMoltenVK.dylib"],
    ];
    NSFileManager *fm = [NSFileManager defaultManager];
    for (NSString *p in cands) {
        if ([fm fileExistsAtPath:p]) return p;
    }
    return nil;
}

+ (NSString *)defaultRootfsPath {
    NSString *saved = [[NSUserDefaults standardUserDefaults] stringForKey:@"ILXRootfsPath"];
    NSFileManager *fm = [NSFileManager defaultManager];
    if (saved.length > 0 && [fm fileExistsAtPath:saved]) return saved;

    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSArray<NSString *> *cands = @[
        [docs stringByAppendingPathComponent:@"alpine_root"],
        [docs stringByAppendingPathComponent:@"rootfs"],
        [docs stringByAppendingPathComponent:@"debian_root"],
        [[[NSBundle mainBundle] bundlePath] stringByAppendingPathComponent:@"rootfs"],
    ];
    for (NSString *c in cands) {
        if ([fm fileExistsAtPath:[c stringByAppendingPathComponent:@"bin/sh"]] ||
            [fm fileExistsAtPath:[c stringByAppendingPathComponent:@"usr/bin/sh"]]) {
            return c;
        }
    }
    return [docs stringByAppendingPathComponent:@"alpine_root"];
}

- (void)ensureResolvConfInRootfs:(NSString *)rootfs {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *etcDir = [rootfs stringByAppendingPathComponent:@"etc"];
    NSString *resolv = [etcDir stringByAppendingPathComponent:@"resolv.conf"];
    if ([fm fileExistsAtPath:etcDir] && ![fm fileExistsAtPath:resolv]) {
        [@"nameserver 1.1.1.1\nnameserver 8.8.8.8\n" writeToFile:resolv
                                                       atomically:YES
                                                         encoding:NSUTF8StringEncoding
                                                            error:nil];
    }
    NSString *tmpDir = [rootfs stringByAppendingPathComponent:@"tmp"];
    if (![fm fileExistsAtPath:tmpDir]) {
        [fm createDirectoryAtPath:tmpDir withIntermediateDirectories:YES attributes:nil error:nil];
    }
    NSString *rootHome = [rootfs stringByAppendingPathComponent:@"root"];
    if (![fm fileExistsAtPath:rootHome]) {
        [fm createDirectoryAtPath:rootHome withIntermediateDirectories:YES attributes:nil error:nil];
    }
    NSString *hostMount = [rootfs stringByAppendingPathComponent:@"host"];
    if (![fm fileExistsAtPath:hostMount]) {
        [fm createDirectoryAtPath:hostMount withIntermediateDirectories:YES attributes:nil error:nil];
    }
    /* Enable XFCE's XComposite/XRender compositor (Xvnc now enables +extension
       Composite) while keeping vblank_mode=off so Mesa Kopper+Zink never hits
       xcb_dri3_buffer_from_pixmap NULL-deref on Xvnc (which lacks DRI3). */
    NSString *xfconfDir = [rootHome stringByAppendingPathComponent:@".config/xfce4/xfconf/xfce-perchannel-xml"];
    NSString *xfwmXml   = [xfconfDir stringByAppendingPathComponent:@"xfwm4.xml"];
    NSString *existing  = [NSString stringWithContentsOfFile:xfwmXml encoding:NSUTF8StringEncoding error:nil];
    BOOL needsWrite = (!existing ||
                       ![existing containsString:@"name=\"vblank_mode\" type=\"string\" value=\"off\""] ||
                       [existing containsString:@"name=\"use_compositing\" type=\"bool\" value=\"false\""]);
    if (needsWrite) {
        [fm createDirectoryAtPath:xfconfDir withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *outXml = existing;
        if (outXml.length > 0 && [outXml containsString:@"<property name=\"general\""]) {
            /* Preserve user's other xfwm4 settings, set vblank_mode=off and use_compositing=true. */
            outXml = [outXml stringByReplacingOccurrencesOfString:@"name=\"use_compositing\" type=\"bool\" value=\"false\""
                                                       withString:@"name=\"use_compositing\" type=\"bool\" value=\"true\""];
            for (NSString *bad in @[@"auto", @"glx", @"xpresent"]) {
                outXml = [outXml stringByReplacingOccurrencesOfString:
                          [NSString stringWithFormat:@"name=\"vblank_mode\" type=\"string\" value=\"%@\"", bad]
                                                           withString:@"name=\"vblank_mode\" type=\"string\" value=\"off\""];
            }
            if (![outXml containsString:@"name=\"vblank_mode\""]) {
                outXml = [outXml stringByReplacingOccurrencesOfString:@"<property name=\"general\" type=\"empty\">"
                                                           withString:@"<property name=\"general\" type=\"empty\">\n    <property name=\"vblank_mode\" type=\"string\" value=\"off\"/>"];
            }
            if (![outXml containsString:@"name=\"use_compositing\""]) {
                outXml = [outXml stringByReplacingOccurrencesOfString:@"<property name=\"general\" type=\"empty\">"
                                                           withString:@"<property name=\"general\" type=\"empty\">\n    <property name=\"use_compositing\" type=\"bool\" value=\"true\"/>"];
            }
        } else {
            outXml =
                @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                @"<channel name=\"xfwm4\" version=\"1.0\">\n"
                @"  <property name=\"general\" type=\"empty\">\n"
                @"    <property name=\"use_compositing\" type=\"bool\" value=\"true\"/>\n"
                @"    <property name=\"vblank_mode\" type=\"string\" value=\"off\"/>\n"
                @"  </property>\n"
                @"</channel>\n";
        }
        [outXml writeToFile:xfwmXml atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
    /* Seed /dev/kmsg backing file with Linux boot lines if empty/absent. */
    NSString *kmsgPath = [tmpDir stringByAppendingPathComponent:@".ilx-kmsg"];
    if (![fm fileExistsAtPath:kmsgPath]) {
        ILXSettings *cfg = [ILXSettings shared];
        ilx_kmsg_append(rootfs, 6, @"Linux version 6.1.0-ilinux (aarch64-ios) #1 SMP PREEMPT_DYNAMIC");
        NSString *memLine = cfg.memoryLimitMB > 0
            ? [NSString stringWithFormat:@"Memory: Linux guest limit %ld MiB (userland OOM killer %@)",
               (long)cfg.memoryLimitMB, cfg.enableOomKiller ? @"enabled" : @"disabled"]
            : @"Memory: Host RAM (unlimited)";
        ilx_kmsg_append(rootfs, 6, memLine);
    }
}

- (BOOL)startWithCols:(int)cols rows:(int)rows error:(NSError **)error {
    [self stop];

    NSString *helper = [[self class] bundledHelperPath];
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm isExecutableFileAtPath:helper]) {
        if (error) {
            *error = [NSError errorWithDomain:@"ILXProcessSession" code:1 userInfo:@{
                NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Helper binary missing or not executable: %@", helper]
            }];
        }
        return NO;
    }
    if (![fm fileExistsAtPath:self.rootfsPath]) {
        if (error) {
            *error = [NSError errorWithDomain:@"ILXProcessSession" code:2 userInfo:@{
                NSLocalizedDescriptionKey: [NSString stringWithFormat:
                    @"Rootfs not found at:\n%@\n\nExtract an Alpine/Debian aarch64 rootfs there (Files.app -> iLinux/alpine_root) or tap 'Rootfs' to set a custom path.",
                    self.rootfsPath]
            }];
        }
        return NO;
    }

    [self ensureResolvConfInRootfs:self.rootfsPath];

    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)(cols > 10 ? cols : 80);
    ws.ws_row = (unsigned short)(rows > 4 ? rows : 24);

    int mfd = -1, sfd = -1;
    if (openpty(&mfd, &sfd, NULL, NULL, &ws) != 0) {
        if (error) {
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:@{
                NSLocalizedDescriptionKey: [NSString stringWithFormat:@"openpty failed: %s", strerror(errno)]
            }];
        }
        return NO;
    }
    fcntl(mfd, F_SETFD, FD_CLOEXEC);
    fcntl(mfd, F_SETFL, fcntl(mfd, F_GETFL) | O_NONBLOCK);

    /* Configure clean UTF-8 cooked terminal defaults on the PTY. */
    struct termios tio;
    if (tcgetattr(sfd, &tio) == 0) {
        tio.c_iflag |= ICRNL | IUTF8;
        tio.c_oflag |= OPOST | ONLCR;
        tio.c_lflag |= ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
        tcsetattr(sfd, TCSANOW, &tio);
    }

    /* Choose shell inside rootfs (prefer /bin/bash if present, else /bin/sh). */
    NSString *shell = self.shellPath.length ? self.shellPath : @"/bin/sh";
    NSString *guestShell = [self.rootfsPath stringByAppendingPathComponent:[shell substringFromIndex:1]];
    if (![fm fileExistsAtPath:guestShell]) {
        if ([fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"bin/sh"]])
            shell = @"/bin/sh";
        else if ([fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"usr/bin/sh"]])
            shell = @"/usr/bin/sh";
    }

    /* Prepare environment variables for ilinux-ios + AMX/GPU/Vulkan bridge libs. */
    ILXSettings *cfg = [ILXSettings shared];
    NSMutableArray<NSString *> *envArr = [NSMutableArray array];
    [envArr addObject:[NSString stringWithFormat:@"ILX_ROOT=%@", self.rootfsPath]];
    [envArr addObject:[NSString stringWithFormat:@"ILX_LIBS=%@", [[self class] bundledGuestLibsPath]]];
    [envArr addObject:[NSString stringWithFormat:@"ILX_MEM_LIMIT_MB=%ld", (long)cfg.memoryLimitMB]];
    [envArr addObject:(cfg.enableNonPieDBT ? @"ILX_NONPIE_DBT=1" : @"ILX_NONPIE_DBT=0")];
    [envArr addObject:@"ILX_NO_SHARE_CWD=1"];
    [envArr addObject:@"ILX_HOME=/root"];
    [envArr addObject:@"ILX_CHDIR=/root"];
    [envArr addObject:@"DISPLAY=:0"];
    [envArr addObject:@"TERM=xterm-256color"];
    [envArr addObject:@"COLORTERM=truecolor"];
    [envArr addObject:@"LANG=C.UTF-8"];
    [envArr addObject:@"LC_ALL=C.UTF-8"];
    [envArr addObject:@"LC_CTYPE=C.UTF-8"];
    [envArr addObject:@"HOME=/root"];
    [envArr addObject:@"XDG_RUNTIME_DIR=/tmp"];
    [envArr addObject:@"SDL_AUDIODRIVER=dsp"];
    [envArr addObject:@"ALSOFT_DRIVERS=oss"];
    /* Sync iOS local timezone to Linux guest via POSIX TZ (sign is inverted: GMT+8 -> UTC-8). */
    NSInteger gmtOff = [[NSTimeZone localTimeZone] secondsFromGMT];
    NSInteger absOff = gmtOff < 0 ? -gmtOff : gmtOff;
    NSInteger tzH = absOff / 3600;
    NSInteger tzM = (absOff % 3600) / 60;
    NSString *tzSign = (gmtOff >= 0) ? @"-" : @"+";
    if (tzM > 0) {
        [envArr addObject:[NSString stringWithFormat:@"TZ=UTC%@%ld:%02ld", tzSign, (long)tzH, (long)tzM]];
    } else {
        [envArr addObject:[NSString stringWithFormat:@"TZ=UTC%@%ld", tzSign, (long)tzH]];
    }
    [envArr addObject:@"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"];
    /* OpenGL / OpenGLES Backend Selection */
    NSString *bundledLibs = [[self class] bundledGuestLibsPath];
    NSString *glesDir  = [bundledLibs stringByAppendingPathComponent:@"gles"];
    NSString *gl4esDir = [bundledLibs stringByAppendingPathComponent:@"gl4es"];
    BOOL hasGLES  = [fm fileExistsAtPath:[glesDir stringByAppendingPathComponent:@"libEGL.so.1"]];
    BOOL hasGL4ES = [fm fileExistsAtPath:[gl4esDir stringByAppendingPathComponent:@"libGL.so.1"]];

    switch (cfg.glBackend) {
    case ILXGLBackendNativeGLESAndGL4ES:
        if (hasGLES && hasGL4ES) {
            [envArr addObject:@"LD_LIBRARY_PATH=/ilx/lib/gl4es:/ilx/lib/gles"];
        } else if (hasGLES) {
            [envArr addObject:@"LD_LIBRARY_PATH=/ilx/lib/gles"];
        }
        [envArr addObject:@"LIBGL_ES=2"];
        [envArr addObject:@"LIBGL_NOBANNER=1"];
        [envArr addObject:@"LIBGL_SILENTSTUB=1"];
        [envArr addObject:@"MOZ_X11_EGL=1"];
        /* Keep Mesa GLX (used by OpenGL 4.3+ Core Profile apps like Blender) on clean
           llvmpipe 4.5 Core instead of probing Zink (Mesa 24 drisw_glx ignores
           MESA_LOADER_DRIVER_OVERRIDE alone and still probes Zink unless
           LIBGL_ALWAYS_SOFTWARE=1 is set). GL4ES, Native Apple GLES, and MoltenVK
           Vulkan ignore LIBGL_ALWAYS_SOFTWARE and remain GPU-accelerated. */
        [envArr addObject:@"LIBGL_ALWAYS_SOFTWARE=1"];
        [envArr addObject:@"MESA_LOADER_DRIVER_OVERRIDE=swrast"];
        break;
    case ILXGLBackendNativeGLESOnly:
        if (hasGLES) {
            [envArr addObject:@"LD_LIBRARY_PATH=/ilx/lib/gles"];
        }
        [envArr addObject:@"MOZ_X11_EGL=1"];
        [envArr addObject:@"LIBGL_ALWAYS_SOFTWARE=1"];
        [envArr addObject:@"MESA_LOADER_DRIVER_OVERRIDE=swrast"];
        break;
    case ILXGLBackendZink: {
        BOOL hasZink = [fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"usr/lib/xorg/modules/dri/zink_dri.so"]] ||
                       [fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"usr/lib/aarch64-linux-gnu/dri/zink_dri.so"]] ||
                       [fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"usr/lib/dri/zink_dri.so"]] ||
                       [fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:@"usr/lib/dri/libdril_dri.so"]];
        if (hasZink) {
            [envArr addObject:@"MESA_LOADER_DRIVER_OVERRIDE=zink"];
            [envArr addObject:@"LIBGL_KOPPER_DRI2=1"];
            [envArr addObject:@"MVK_CONFIG_USE_METAL_PRIVATE_API=1"];
            [envArr addObject:@"MESA_GL_VERSION_OVERRIDE=4.5"];
            [envArr addObject:@"MESA_GLSL_VERSION_OVERRIDE=450"];
            /* MoltenVK natively supports MTLVertexFormat{Int,UInt}1010102Normalized
               but omits the unnormalized SSCALED/USCALED variants, causing Mesa Zink
               to hide GL_ARB_vertex_type_2_10_10_10_rev. Enabling it unlocks packed
               10-10-10-2 vertex normals in Blender 4.4+ Workbench/EEVEE Next. */
            [envArr addObject:@"MESA_EXTENSION_OVERRIDE=+GL_ARB_vertex_type_2_10_10_10_rev"];
        }
        break;
    }
    case ILXGLBackendSoftware:
        [envArr addObject:@"LIBGL_ALWAYS_SOFTWARE=1"];
        [envArr addObject:@"MESA_LOADER_DRIVER_OVERRIDE=swrast"];
        break;
    }

    /* Vulkan Backend Selection (completely independent from OpenGLES) */
    switch (cfg.vulkanBackend) {
    case ILXVulkanBackendMoltenVK: {
        [envArr addObject:@"VK_ICD_FILENAMES=/ilx/lib/ilx_vk_icd.json"];
        NSString *mvk = [[self class] bundledMoltenVKPath];
        if (mvk.length > 0) {
            [envArr addObject:[NSString stringWithFormat:@"ILX_VULKAN_ICD=%@", mvk]];
        }
        [envArr addObject:@"MVK_CONFIG_USE_METAL_PRIVATE_API=1"];
        [envArr addObject:(cfg.verboseLog ? @"MVK_CONFIG_LOG_LEVEL=3" : @"MVK_CONFIG_LOG_LEVEL=1")];
        break;
    }
    case ILXVulkanBackendLavapipe: {
        NSString *lvpGuest = nil;
        for (NSString *cand in @[
            @"usr/share/vulkan/icd.d/lvp_icd.aarch64.json",
            @"usr/share/vulkan/icd.d/lvp_icd.json",
        ]) {
            if ([fm fileExistsAtPath:[self.rootfsPath stringByAppendingPathComponent:cand]]) {
                lvpGuest = [@"/" stringByAppendingString:cand];
                break;
            }
        }
        if (lvpGuest) {
            [envArr addObject:[NSString stringWithFormat:@"VK_ICD_FILENAMES=%@", lvpGuest]];
        }
        break;
    }
    case ILXVulkanBackendDisabled:
        [envArr addObject:@"VK_ICD_FILENAMES=/dev/null"];
        break;
    }
    if (cfg.skipX18Probe) {
        [envArr addObject:@"ILX_NO_X18_PROBE=1"];
    }
    if (cfg.verboseLog) {
        [envArr addObject:@"ILX_VERBOSE=1"];
    }

    const char *argv[4] = {
        helper.fileSystemRepresentation,
        shell.UTF8String,
        "-i",
        NULL
    };
    const char **envp = (const char **)calloc(envArr.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < envArr.count; i++) {
        envp[i] = envArr[i].UTF8String;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, sfd, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, sfd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, sfd, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, sfd);
    posix_spawn_file_actions_addclose(&actions, mfd);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETSID;
    posix_spawnattr_setflags(&attr, flags);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, helper.fileSystemRepresentation, &actions, &attr,
                         (char *const *)argv, (char *const *)envp);
    free(envp);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(sfd);

    if (rc != 0) {
        close(mfd);
        if (error) {
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:rc userInfo:@{
                NSLocalizedDescriptionKey: [NSString stringWithFormat:@"posix_spawn(ilinux-ios) failed: %s (%d)", strerror(rc), rc]
            }];
        }
        return NO;
    }

    self.masterFd = mfd;
    self.childPid = pid;
    self.running = YES;

    __weak typeof(self) weakSelf = self;
    dispatch_source_t rsrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)mfd, 0, self.ioQueue);
    dispatch_source_set_event_handler(rsrc, ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (!s || s.masterFd < 0) return;
        uint8_t buf[8192];
        ssize_t n = read(s.masterFd, buf, sizeof buf);
        if (n > 0) {
            NSData *chunk = [NSData dataWithBytes:buf length:(NSUInteger)n];
            dispatch_async(dispatch_get_main_queue(), ^{
                if (s.onOutput) s.onOutput(chunk);
            });
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            if (s.readSource) dispatch_source_cancel(s.readSource);
        }
    });
    dispatch_source_set_cancel_handler(rsrc, ^{
        if (mfd >= 0) close(mfd);
    });
    self.readSource = rsrc;
    dispatch_resume(rsrc);

    dispatch_source_t psrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid,
                                                    DISPATCH_PROC_EXIT, self.ioQueue);
    dispatch_source_set_event_handler(psrc, ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        int st = 0;
        waitpid(pid, &st, WNOHANG);
        s.running = NO;
        s.childPid = -1;
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : st);
        NSString *rebootMarker = [s.rootfsPath stringByAppendingPathComponent:@"tmp/.ilx_reboot"];
        if ([[NSFileManager defaultManager] fileExistsAtPath:rebootMarker]) {
            [[NSFileManager defaultManager] removeItemAtPath:rebootMarker error:nil];
            code = 199;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (s.onExit) s.onExit(code);
        });
        if (s.procSource) dispatch_source_cancel(s.procSource);
    });
    self.procSource = psrc;
    dispatch_resume(psrc);
    [self startOomMonitor];

    return YES;
}

#pragma mark - Userland Linux OOM Killer

- (void)startOomMonitor {
    [self stopOomMonitor];
    __weak typeof(self) ws = self;

    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self.oomQueue);
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)),
                              (uint64_t)(0.35 * NSEC_PER_SEC), (uint64_t)(0.1 * NSEC_PER_SEC));
    dispatch_source_set_event_handler(timer, ^{
        [ws evaluateOomPressureUrgent:NO reason:@"limit"];
    });
    self.oomTimer = timer;
    dispatch_resume(timer);

    dispatch_source_t mp = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                  DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                                  self.oomQueue);
    dispatch_source_set_event_handler(mp, ^{
        unsigned long lvl = dispatch_source_get_data(mp);
        BOOL crit = (lvl & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0;
        [ws evaluateOomPressureUrgent:crit reason:(crit ? @"iOS memory critical" : @"iOS memory warning")];
    });
    self.memPressureSource = mp;
    dispatch_resume(mp);
}

- (void)stopOomMonitor {
    if (self.oomTimer) {
        dispatch_source_cancel(self.oomTimer);
        self.oomTimer = nil;
    }
    if (self.memPressureSource) {
        dispatch_source_cancel(self.memPressureSource);
        self.memPressureSource = nil;
    }
}

- (void)onMemoryWarningNotification:(NSNotification *)note {
    (void)note;
    __weak typeof(self) ws = self;
    dispatch_async(self.oomQueue, ^{
        [ws evaluateOomPressureUrgent:YES reason:@"UIKit memory warning"];
    });
}

- (void)evaluateOomPressureUrgent:(BOOL)urgent reason:(NSString *)reason {
    ILXSettings *cfg = [ILXSettings shared];
    if (!cfg.enableOomKiller) return;
    NSInteger limitMB = cfg.memoryLimitMB;
    if (limitMB <= 0 && !urgent) return;

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (now - self.lastOomKillTime < 1.0) return;

    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return;
    struct kinfo_proc *kp = (struct kinfo_proc *)malloc(sz);
    if (!kp) return;
    if (sysctl(mib, 4, kp, &sz, NULL, 0) != 0) { free(kp); return; }

    typedef struct {
        pid_t    pid;
        pid_t    ppid;
        uint64_t footprint;
        int      adj;
        int      hasChild;
    } OomCand;

    OomCand cands[256];
    int nc = 0;
    size_t cnt = sz / sizeof(*kp);
    pid_t myPid = getpid();
    uint64_t totalFootprint = 0;

    for (size_t i = 0; i < cnt && nc < 256; i++) {
        if (kp[i].kp_proc.p_stat == SZOMB) continue;
        pid_t p = kp[i].kp_proc.p_pid;
        if (p <= 1 || p == myPid) continue;
        if (strcmp(kp[i].kp_proc.p_comm, "ilinux-ios") != 0) continue;
        uint64_t fp = ilx_pid_phys_footprint(p);
        cands[nc].pid       = p;
        cands[nc].ppid      = kp[i].kp_eproc.e_ppid;
        cands[nc].footprint = fp;
        cands[nc].adj       = ilx_read_oom_adj(self.rootfsPath, p);
        cands[nc].hasChild  = 0;
        totalFootprint += fp;
        nc++;
    }
    free(kp);
    if (nc == 0) return;

    uint64_t limitBytes = (limitMB > 0) ? ((uint64_t)limitMB * 1024ULL * 1024ULL) : 0;
    BOOL overLimit = (limitBytes > 0 && totalFootprint > limitBytes);
    BOOL overUrgent = (urgent && totalFootprint > 256ULL * 1024ULL * 1024ULL);
    if (!overLimit && !overUrgent) return;

    /* Mark non-leaf processes so leaf workers/tabs break ties ahead of parents. */
    for (int i = 0; i < nc; i++) {
        for (int j = 0; j < nc; j++) {
            if (cands[j].ppid == cands[i].pid) { cands[i].hasChild = 1; break; }
        }
    }

    pid_t rootShell = self.childPid;
    pid_t dispPid   = self.protectedDisplayPid;
    uint64_t denom  = (limitBytes > 0) ? limitBytes : totalFootprint;
    if (denom < 1024ULL * 1024ULL) denom = 1024ULL * 1024ULL;

    int bestIdx = -1;
    int64_t bestScore = INT64_MIN;
    for (int i = 0; i < nc; i++) {
        pid_t p = cands[i].pid;
        /* Protect structural roles (login shell = init, managed display server) and OOM_SCORE_ADJ_MIN (-1000). */
        if (p == rootShell || p == dispPid) continue;
        if (cands[i].adj <= -1000) continue;
        if (cands[i].footprint < 16ULL * 1024ULL * 1024ULL) continue;

        /* Linux mm/oom_kill.c oom_badness: (footprint/limit)*1000 + oom_score_adj (+10 leaf tie-breaker). */
        int64_t score = (int64_t)((cands[i].footprint * 1000ULL) / denom)
                      + (int64_t)cands[i].adj
                      + (cands[i].hasChild ? 0 : 10);
        if (score > bestScore) {
            bestScore = score;
            bestIdx = i;
        }
    }
    if (bestIdx < 0) return;

    OomCand v = cands[bestIdx];
    char comm[64];
    ilx_pid_guest_comm(v.pid, comm, sizeof comm);

    self.lastOomKillTime = now;
    kill(v.pid, SIGKILL);

    if (self.rootfsPath.length > 0) {
        NSString *f1 = [self.rootfsPath stringByAppendingPathComponent:[NSString stringWithFormat:@"tmp/.ilx-oom-%d", (int)v.pid]];
        NSString *f2 = [self.rootfsPath stringByAppendingPathComponent:[NSString stringWithFormat:@"tmp/.ilx-oom-adj-%d", (int)v.pid]];
        unlink(f1.fileSystemRepresentation);
        unlink(f2.fileSystemRepresentation);
    }

    /* Log to Linux kernel ring buffer (/dev/kmsg -> dmesg) in authentic kernel
       OOM format, without injecting unsolicited text into the interactive shell
       or launching external GUI popups from the host. */
    NSString *kmsg = [NSString stringWithFormat:
        @"Out of memory: Killed process %d (%s) anon-rss:%llukB, total-rss:%llukB, limit:%ldkB, oom_score_adj:%d (%@)",
        (int)v.pid, comm,
        (unsigned long long)(v.footprint / 1024ULL),
        (unsigned long long)(totalFootprint / 1024ULL),
        (long)(limitMB * 1024L), v.adj, reason];
    ilx_kmsg_append(self.rootfsPath, 3 /* KERN_ERR */, kmsg);
}

- (void)writeData:(NSData *)data {
    if (!data.length || self.masterFd < 0) return;
    int fd = self.masterFd;
    dispatch_async(self.ioQueue, ^{
        const uint8_t *p = (const uint8_t *)data.bytes;
        size_t left = data.length;
        while (left > 0) {
            ssize_t w = write(fd, p, left);
            if (w > 0) { p += w; left -= (size_t)w; }
            else if (w < 0 && (errno == EINTR || errno == EAGAIN)) { usleep(1000); }
            else break;
        }
    });
}

- (void)writeUTF8String:(NSString *)str {
    NSData *d = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (d) [self writeData:d];
}

- (void)resizeCols:(int)cols rows:(int)rows {
    if (self.masterFd < 0 || cols < 10 || rows < 4) return;
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    ioctl(self.masterFd, TIOCSWINSZ, &ws);
}

- (void)sendSignal:(int)sig {
    if (self.childPid > 0) kill(-self.childPid, sig);
}

- (void)stop {
    [self stopOomMonitor];
    self.running = NO;
    if (self.childPid > 0) {
        pid_t p = self.childPid;
        self.childPid = -1;
        kill(-p, SIGHUP);
        kill(p, SIGTERM);
        waitpid(p, NULL, WNOHANG);
    }
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    if (self.readSource) {
        dispatch_source_cancel(self.readSource);
        self.readSource = nil;
    } else if (self.masterFd >= 0) {
        close(self.masterFd);
    }
    self.masterFd = -1;
    if (self.procSource) {
        dispatch_source_cancel(self.procSource);
        self.procSource = nil;
    }
}

- (void)killAllGuestProcessesAndCleanTmp {
    [self stop];
    /* Sweep all surviving ilinux-ios child/daemon processes (sshd, Xvnc, dbus, xfce, etc.). */
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) == 0 && sz > 0) {
        struct kinfo_proc *kp = (struct kinfo_proc *)malloc(sz);
        if (kp) {
            if (sysctl(mib, 4, kp, &sz, NULL, 0) == 0) {
                size_t cnt = sz / sizeof(*kp);
                pid_t myPid = getpid();
                for (size_t i = 0; i < cnt; i++) {
                    pid_t p = kp[i].kp_proc.p_pid;
                    if (p > 1 && p != myPid && strcmp(kp[i].kp_proc.p_comm, "ilinux-ios") == 0) {
                        kill(p, SIGKILL);
                    }
                }
            }
            free(kp);
        }
    }
    /* Remove stale display/IPC lock files inside guest /tmp so reboot starts clean. */
    if (self.rootfsPath.length > 0) {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *tmp = [self.rootfsPath stringByAppendingPathComponent:@"tmp"];
        for (NSString *rel in @[@".ilx_reboot", @".ilx-kmsg", @".X0-lock", @"Xvfb_screen0", @".X11-unix/X0", @"ilx-sysvshm"]) {
            [fm removeItemAtPath:[tmp stringByAppendingPathComponent:rel] error:nil];
        }
        NSArray<NSString *> *tmpItems = [fm contentsOfDirectoryAtPath:tmp error:nil];
        for (NSString *item in tmpItems) {
            if ([item hasPrefix:@".ilx-oom-"]) {
                [fm removeItemAtPath:[tmp stringByAppendingPathComponent:item] error:nil];
            }
        }
    }
    /* Reap any zombie child processes spawned by iLinux.app (e.g. Xvnc/Xvfb/shell) */
    usleep(50000);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    /* Clear stale host shadow sockets under /tmp/.ilx-abs-<uid> */
    NSString *absDir = [NSString stringWithFormat:@"/tmp/.ilx-abs-%u", (unsigned)getuid()];
    [[NSFileManager defaultManager] removeItemAtPath:absDir error:nil];
}

@end
