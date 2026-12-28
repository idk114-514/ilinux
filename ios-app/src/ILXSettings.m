#import "ILXSettings.h"
#import <sys/sysctl.h>

static NSInteger ilx_default_mem_limit_mb(void) {
    uint64_t memsize = 0;
    size_t sz = sizeof memsize;
    if (sysctlbyname("hw.memsize", &memsize, &sz, NULL, 0) == 0 && memsize > 0) {
        NSInteger mb = (NSInteger)(memsize / (1024ULL * 1024ULL));
        if (mb >= 7500) return 4096;
        if (mb >= 5500) return 3072;
    }
    return 2048;
}

NSString * const ILXSettingsDidChangeNotification = @"ILXSettingsDidChangeNotification";

static const ILXThemePalette kThemes[] = {
    {
        .name = "Tokyo Night",
        .bg = 0xFF0F111A, .fg = 0xFFE2E8F0, .cursor = 0xFF7AA2F7,
        .selection = 0xFF364A82, .barBg = 0xFF161926,
        .ansi = {
            0xFF1A1B26, 0xFFF7768E, 0xFF9ECE6A, 0xFFE0AF68,
            0xFF7AA2F7, 0xFFBB9AF7, 0xFF7DCFFF, 0xFFC0CAF5,
            0xFF565F89, 0xFFFF899D, 0xFFB9F27C, 0xFFFFC777,
            0xFF8DB6FF, 0xFFD0B2FF, 0xFFA4DAFF, 0xFFFFFFFF,
        }
    },
    {
        .name = "Pure Black (OLED)",
        .bg = 0xFF000000, .fg = 0xFFE6EDF3, .cursor = 0xFF58A6FF,
        .selection = 0xFF264F78, .barBg = 0xFF0D0F14,
        .ansi = {
            0xFF000000, 0xFFFF7B72, 0xFF3FB950, 0xFFD29922,
            0xFF58A6FF, 0xFFBC8CFF, 0xFF39C5CF, 0xFFB1BAC4,
            0xFF6E7681, 0xFFFFA198, 0xFF56D364, 0xFFE3B341,
            0xFF79C0FF, 0xFFD2A8FF, 0xFF56D4DD, 0xFFFFFFFF,
        }
    },
    {
        .name = "Dracula",
        .bg = 0xFF1E1F29, .fg = 0xFFF8F8F2, .cursor = 0xFFBD93F9,
        .selection = 0xFF44475A, .barBg = 0xFF242634,
        .ansi = {
            0xFF21222C, 0xFFFF5555, 0xFF50FA7B, 0xFFF1FA8C,
            0xFFBD93F9, 0xFFFF79C6, 0xFF8BE9FD, 0xFFF8F8F2,
            0xFF6272A4, 0xFFFF6E6E, 0xFF69FF94, 0xFFFFFFA5,
            0xFFD6ACFF, 0xFFFF92DF, 0xFFA4FFFF, 0xFFFFFFFF,
        }
    },
    {
        .name = "Solarized Dark",
        .bg = 0xFF002B36, .fg = 0xFF93A1A1, .cursor = 0xFF268BD2,
        .selection = 0xFF073642, .barBg = 0xFF073642,
        .ansi = {
            0xFF073642, 0xFFDC322F, 0xFF859900, 0xFFB58900,
            0xFF268BD2, 0xFFD33682, 0xFF2AA198, 0xFFEEE8D5,
            0xFF586E75, 0xFFCB4B16, 0xFF586E75, 0xFF657B83,
            0xFF839496, 0xFF6C71C4, 0xFF93A1A1, 0xFFFDF6E3,
        }
    },
    {
        .name = "Monokai Pro",
        .bg = 0xFF1E1E1E, .fg = 0xFFFCFCFA, .cursor = 0xFFFFD866,
        .selection = 0xFF49483E, .barBg = 0xFF272727,
        .ansi = {
            0xFF2D2A2E, 0xFFFF6188, 0xFFA9DC76, 0xFFFFD866,
            0xFFFC9867, 0xFFAB9DF2, 0xFF78DCE8, 0xFFFCFCFA,
            0xFF727072, 0xFFFF6188, 0xFFA9DC76, 0xFFFFD866,
            0xFFFC9867, 0xFFAB9DF2, 0xFF78DCE8, 0xFFFFFFFF,
        }
    },
};

static const NSInteger kThemeCount = (NSInteger)(sizeof(kThemes) / sizeof(kThemes[0]));

@implementation ILXSettings

+ (instancetype)shared {
    static ILXSettings *inst;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        inst = [[ILXSettings alloc] init];
    });
    return inst;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        [ud registerDefaults:@{
            @"ILXShellPath": @"/bin/sh",
            @"ILXEnableAMX": @YES,
            @"ILXGLBackend": @(ILXGLBackendNativeGLESAndGL4ES),
            @"ILXVulkanBackend": @(ILXVulkanBackendMoltenVK),
            @"ILXDisplayResolution": @(ILXDisplayResolutionAuto),
            @"ILXCustomDisplayWidth": @1280,
            @"ILXCustomDisplayHeight": @720,
            @"ILXEnableVulkan": @YES,
            @"ILXEnableNativeGLES": @YES,
            @"ILXForceZinkGL": @NO,
            @"ILXSkipX18Probe": @NO,
            @"ILXVerboseLog": @NO,
            @"ILXKeepAliveBackground": @YES,
            @"ILXMemoryLimitMB": @(ilx_default_mem_limit_mb()),
            @"ILXEnableOomKiller": @YES,
            @"ILXEnableNonPieDBT": @YES,
            @"ILXThemeIndex": @0,
            @"ILXFontSize": @13.0,
            @"ILXCursorStyle": @0,
            @"ILXCursorBlink": @YES,
            @"ILXScrollbackLines": @1500,
            @"ILXHapticFeedback": @YES,
            @"ILXCompactLandscapeBar": @YES,
        }];
    }
    return self;
}

+ (NSInteger)themeCount {
    return kThemeCount;
}

+ (const ILXThemePalette *)paletteAtIndex:(NSInteger)index {
    if (index < 0 || index >= kThemeCount) index = 0;
    return &kThemes[index];
}

- (const ILXThemePalette *)currentPalette {
    return [[self class] paletteAtIndex:self.themeIndex];
}

+ (BOOL)looksLikeRootfs:(NSString *)dir {
    NSFileManager *fm = [NSFileManager defaultManager];
    return [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"bin/sh"]] ||
           [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"bin/busybox"]] ||
           [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"usr/bin/sh"]];
}

+ (NSArray<NSString *> *)discoverRootfsCandidates {
    NSMutableArray<NSString *> *found = [NSMutableArray array];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: @"/var/mobile/Documents";

    NSArray<NSString *> *directCandidates = @[
        [docs stringByAppendingPathComponent:@"alpine_root"],
        [docs stringByAppendingPathComponent:@"debian_root"],
        [docs stringByAppendingPathComponent:@"rootfs"],
        @"/var/mobile/Documents/alpine_root",
        @"/var/mobile/Documents/debian_root",
        @"/var/mobile/alpine_root",
        @"/var/mobile/debian_root",
        @"/var/mobile/ilx_root",
        @"/var/jb/var/mobile/alpine_root",
    ];
    for (NSString *c in directCandidates) {
        if ([self looksLikeRootfs:c] && ![found containsObject:c]) {
            [found addObject:c];
        }
    }
    /* Scan RootHide .jbroot-* directories for alpine_root / debian_root */
    NSArray<NSString *> *bundleApps = [fm contentsOfDirectoryAtPath:@"/var/containers/Bundle/Application" error:nil];
    for (NSString *entry in bundleApps) {
        if ([entry hasPrefix:@".jbroot-"]) {
            NSString *vm = [[@"/var/containers/Bundle/Application" stringByAppendingPathComponent:entry] stringByAppendingPathComponent:@"var/mobile"];
            for (NSString *name in @[@"alpine_root", @"debian_root", @"rootfs", @"ilx_root"]) {
                NSString *p = [vm stringByAppendingPathComponent:name];
                if ([self looksLikeRootfs:p] && ![found containsObject:p]) [found addObject:p];
            }
        }
    }
    /* Scan immediate subdirectories of Documents for custom rootfs names. */
    NSArray<NSString *> *subs = [fm contentsOfDirectoryAtPath:docs error:nil];
    for (NSString *name in subs) {
        NSString *p = [docs stringByAppendingPathComponent:name];
        if ([self looksLikeRootfs:p] && ![found containsObject:p]) {
            [found addObject:p];
        }
    }
    return found;
}

+ (NSString *)defaultRootfsPath {
    NSString *saved = [[NSUserDefaults standardUserDefaults] stringForKey:@"ILXRootfsPath"];
    if (saved.length > 0) return saved;
    NSArray<NSString *> *found = [self discoverRootfsCandidates];
    if (found.count > 0) return found.firstObject;
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: @"/var/mobile/Documents";
    return [docs stringByAppendingPathComponent:@"alpine_root"];
}

- (NSString *)rootfsPath {
    return [[self class] defaultRootfsPath];
}

- (void)setRootfsPath:(NSString *)rootfsPath {
    [[NSUserDefaults standardUserDefaults] setObject:rootfsPath forKey:@"ILXRootfsPath"];
}

- (NSString *)shellPath {
    NSString *s = [[NSUserDefaults standardUserDefaults] stringForKey:@"ILXShellPath"];
    return s.length ? s : @"/bin/sh";
}

- (void)setShellPath:(NSString *)shellPath {
    [[NSUserDefaults standardUserDefaults] setObject:shellPath forKey:@"ILXShellPath"];
}

- (BOOL)enableAMX { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXEnableAMX"]; }
- (void)setEnableAMX:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXEnableAMX"]; }

- (ILXGLBackend)glBackend {
    NSInteger v = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXGLBackend"];
    if (v < 0 || v > ILXGLBackendSoftware) v = ILXGLBackendNativeGLESAndGL4ES;
    return (ILXGLBackend)v;
}
- (void)setGlBackend:(ILXGLBackend)v {
    [[NSUserDefaults standardUserDefaults] setInteger:v forKey:@"ILXGLBackend"];
    [[NSUserDefaults standardUserDefaults] setBool:(v == ILXGLBackendNativeGLESAndGL4ES || v == ILXGLBackendNativeGLESOnly) forKey:@"ILXEnableNativeGLES"];
    [[NSUserDefaults standardUserDefaults] setBool:(v == ILXGLBackendZink) forKey:@"ILXForceZinkGL"];
}

- (ILXVulkanBackend)vulkanBackend {
    NSInteger v = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXVulkanBackend"];
    if (v < 0 || v > ILXVulkanBackendDisabled) v = ILXVulkanBackendMoltenVK;
    return (ILXVulkanBackend)v;
}
- (void)setVulkanBackend:(ILXVulkanBackend)v {
    [[NSUserDefaults standardUserDefaults] setInteger:v forKey:@"ILXVulkanBackend"];
    [[NSUserDefaults standardUserDefaults] setBool:(v == ILXVulkanBackendMoltenVK) forKey:@"ILXEnableVulkan"];
}

- (ILXDisplayResolution)displayResolution {
    NSInteger v = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXDisplayResolution"];
    if (v < 0 || v > ILXDisplayResolutionCustom) v = ILXDisplayResolutionAuto;
    return (ILXDisplayResolution)v;
}
- (void)setDisplayResolution:(ILXDisplayResolution)v {
    [[NSUserDefaults standardUserDefaults] setInteger:v forKey:@"ILXDisplayResolution"];
}
- (NSInteger)customDisplayWidth {
    NSInteger w = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXCustomDisplayWidth"];
    return (w >= 320 && w <= 3840) ? w : 1280;
}
- (void)setCustomDisplayWidth:(NSInteger)w {
    [[NSUserDefaults standardUserDefaults] setInteger:MAX(320, MIN(3840, w)) forKey:@"ILXCustomDisplayWidth"];
}
- (NSInteger)customDisplayHeight {
    NSInteger h = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXCustomDisplayHeight"];
    return (h >= 240 && h <= 3840) ? h : 720;
}
- (void)setCustomDisplayHeight:(NSInteger)h {
    [[NSUserDefaults standardUserDefaults] setInteger:MAX(240, MIN(3840, h)) forKey:@"ILXCustomDisplayHeight"];
}

- (BOOL)enableVulkan { return self.vulkanBackend == ILXVulkanBackendMoltenVK; }
- (void)setEnableVulkan:(BOOL)v { self.vulkanBackend = v ? ILXVulkanBackendMoltenVK : ILXVulkanBackendDisabled; }

- (BOOL)enableNativeGLES {
    ILXGLBackend b = self.glBackend;
    return b == ILXGLBackendNativeGLESAndGL4ES || b == ILXGLBackendNativeGLESOnly;
}
- (void)setEnableNativeGLES:(BOOL)v {
    self.glBackend = v ? ILXGLBackendNativeGLESAndGL4ES : ILXGLBackendSoftware;
}

- (BOOL)forceZinkGL { return self.glBackend == ILXGLBackendZink; }
- (void)setForceZinkGL:(BOOL)v {
    if (v) self.glBackend = ILXGLBackendZink;
    else if (self.glBackend == ILXGLBackendZink) self.glBackend = ILXGLBackendNativeGLESAndGL4ES;
}

- (BOOL)skipX18Probe { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXSkipX18Probe"]; }
- (void)setSkipX18Probe:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXSkipX18Probe"]; }

- (BOOL)verboseLog { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXVerboseLog"]; }
- (void)setVerboseLog:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXVerboseLog"]; }

- (BOOL)keepAliveInBackground { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXKeepAliveBackground"]; }
- (void)setKeepAliveInBackground:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXKeepAliveBackground"]; }

- (NSInteger)memoryLimitMB {
    return [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXMemoryLimitMB"];
}
- (void)setMemoryLimitMB:(NSInteger)v {
    [[NSUserDefaults standardUserDefaults] setInteger:v forKey:@"ILXMemoryLimitMB"];
}

- (BOOL)enableOomKiller { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXEnableOomKiller"]; }
- (void)setEnableOomKiller:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXEnableOomKiller"]; }

- (BOOL)enableNonPieDBT { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXEnableNonPieDBT"]; }
- (void)setEnableNonPieDBT:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXEnableNonPieDBT"]; }

- (NSInteger)themeIndex {
    NSInteger idx = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXThemeIndex"];
    return (idx >= 0 && idx < kThemeCount) ? idx : 0;
}

- (void)setThemeIndex:(NSInteger)themeIndex {
    [[NSUserDefaults standardUserDefaults] setInteger:themeIndex forKey:@"ILXThemeIndex"];
}

- (CGFloat)fontSize {
    double v = [[NSUserDefaults standardUserDefaults] doubleForKey:@"ILXFontSize"];
    if (v < 8.0) v = 13.0;
    return (CGFloat)MAX(8.0, MIN(26.0, v));
}

- (void)setFontSize:(CGFloat)fontSize {
    [[NSUserDefaults standardUserDefaults] setDouble:MAX(8.0, MIN(26.0, fontSize)) forKey:@"ILXFontSize"];
}

- (ILXCursorStyle)cursorStyle {
    return (ILXCursorStyle)[[NSUserDefaults standardUserDefaults] integerForKey:@"ILXCursorStyle"];
}

- (void)setCursorStyle:(ILXCursorStyle)cursorStyle {
    [[NSUserDefaults standardUserDefaults] setInteger:cursorStyle forKey:@"ILXCursorStyle"];
}

- (BOOL)cursorBlink { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXCursorBlink"]; }
- (void)setCursorBlink:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXCursorBlink"]; }

- (NSInteger)scrollbackLines {
    NSInteger n = [[NSUserDefaults standardUserDefaults] integerForKey:@"ILXScrollbackLines"];
    return (n >= 200 && n <= 10000) ? n : 1500;
}

- (void)setScrollbackLines:(NSInteger)scrollbackLines {
    [[NSUserDefaults standardUserDefaults] setInteger:scrollbackLines forKey:@"ILXScrollbackLines"];
}

- (BOOL)hapticFeedback { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXHapticFeedback"]; }
- (void)setHapticFeedback:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXHapticFeedback"]; }

- (BOOL)compactLandscapeBar { return [[NSUserDefaults standardUserDefaults] boolForKey:@"ILXCompactLandscapeBar"]; }
- (void)setCompactLandscapeBar:(BOOL)v { [[NSUserDefaults standardUserDefaults] setBool:v forKey:@"ILXCompactLandscapeBar"]; }

- (void)notifyChanged {
    [[NSNotificationCenter defaultCenter] postNotificationName:ILXSettingsDidChangeNotification object:self];
}

@end
