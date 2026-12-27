/*
 * ILXMetalCanvasView.m - Live Metal Display Backend (Xvfb XWD mmap + RFB 3.8 VNC + Touch Mouse).
 */
#import "ILXMetalCanvasView.h"
#import "ILXProcessSession.h"
#import "ILXSettings.h"
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>

static NSString * const kMetalQuadShader = @"\
#include <metal_stdlib>\n\
using namespace metal;\n\
struct VOut { float4 pos [[position]]; float2 uv; };\n\
vertex VOut ilx_vs(uint vid [[vertex_id]], constant float4 &rect [[buffer(0)]]) {\n\
    float2 p[4] = { {rect.x, rect.y}, {rect.z, rect.y}, {rect.x, rect.w}, {rect.z, rect.w} };\n\
    float2 t[4] = { {0.0, 1.0}, {1.0, 1.0}, {0.0, 0.0}, {1.0, 0.0} };\n\
    VOut o; o.pos = float4(p[vid], 0.0, 1.0); o.uv = t[vid]; return o;\n\
}\n\
fragment float4 ilx_fs(VOut in [[stage_in]],\n\
                       texture2d<float> tex [[texture(0)]],\n\
                       constant float4 &cursor [[buffer(0)]]) {\n\
    constexpr sampler s(mag_filter::linear, min_filter::linear);\n\
    float4 c = tex.sample(s, in.uv);\n\
    float3 col = c.rgb;\n\
    if (cursor.z > 0.5) {\n\
        float cscale = max(1.0, cursor.w / 720.0);\n\
        int cx = int(floor((in.uv.x - cursor.x) * cursor.z / cscale));\n\
        int cy = int(floor((in.uv.y - cursor.y) * cursor.w / cscale));\n\
        if (cx >= 0 && cx < 14 && cy >= 0 && cy < 20) {\n\
            constexpr uint wMask[20] = {\n\
                0x0001u, 0x0003u, 0x0005u, 0x0009u, 0x0011u,\n\
                0x0021u, 0x0041u, 0x0081u, 0x0101u, 0x0201u,\n\
                0x0401u, 0x0801u, 0x0F81u, 0x0091u, 0x0099u,\n\
                0x012Du, 0x0123u, 0x0240u, 0x0240u, 0x0180u\n\
            };\n\
            constexpr uint bMask[20] = {\n\
                0x0000u, 0x0000u, 0x0002u, 0x0006u, 0x000Eu,\n\
                0x001Eu, 0x003Eu, 0x007Eu, 0x00FEu, 0x01FEu,\n\
                0x03FEu, 0x07FEu, 0x007Eu, 0x006Eu, 0x0066u,\n\
                0x00C2u, 0x00C0u, 0x0180u, 0x0180u, 0x0000u\n\
            };\n\
            uint bit = 1u << uint(cx);\n\
            if ((bMask[cy] & bit) != 0u) col = float3(0.05, 0.05, 0.07);\n\
            else if ((wMask[cy] & bit) != 0u) col = float3(0.98, 0.98, 1.0);\n\
        }\n\
    }\n\
    return float4(col, 1.0);\n\
}\n";

static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static ssize_t read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return (ssize_t)got;
}
static ssize_t write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, p + sent, n - sent, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return (ssize_t)sent;
}

/* Hidden UIKeyInput view that brings up the native iOS keyboard + X11 shortcut bar for VNC. */
@interface ILXVNCKeyInputView : UIView <UIKeyInput>
@property (nonatomic, copy, nullable) void (^onInsertText)(NSString *text);
@property (nonatomic, copy, nullable) void (^onDeleteBackward)(void);
@property (nonatomic, strong, nullable) UIView *customAccessoryView;
@end

@implementation ILXVNCKeyInputView
- (BOOL)canBecomeFirstResponder { return YES; }
- (BOOL)hasText { return YES; }
- (UIView *)inputAccessoryView { return self.customAccessoryView; }
- (UITextAutocorrectionType)autocorrectionType { return UITextAutocorrectionTypeNo; }
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSpellCheckingType)spellCheckingType { return UITextSpellCheckingTypeNo; }
- (UITextSmartQuotesType)smartQuotesType { return UITextSmartQuotesTypeNo; }
- (UITextSmartDashesType)smartDashesType { return UITextSmartDashesTypeNo; }
- (UIKeyboardAppearance)keyboardAppearance { return UIKeyboardAppearanceDark; }
- (void)insertText:(NSString *)text {
    if (self.onInsertText) self.onInsertText(text);
}
- (void)deleteBackward {
    if (self.onDeleteBackward) self.onDeleteBackward();
}
@end

typedef NS_ENUM(NSInteger, ILXDisplaySource) {
    ILXDisplaySourceNone = 0,
    ILXDisplaySourceXvfb,
    ILXDisplaySourceVNC,
};

@interface ILXMetalCanvasView () <UIGestureRecognizerDelegate> {
    int      _fbFd;
    void    *_fbMap;
    size_t   _fbMapLen;
    ino_t    _fbInode;
    uint32_t _fbW;
    uint32_t _fbH;
    uint32_t _fbStride;
    size_t   _fbPixelOffset;
    uint32_t _fbStatCounter;
    BOOL     _fbZeroCopy;

    /* Native X11 XTEST input client (used by zero-copy Xvfb mode, no VNC needed!) */
    int      _x11Sock;
    uint32_t _x11RootWin;
    uint8_t  _x11TestOpcode;
    uint8_t  _x11MinKeycode;
    uint8_t  _x11MaxKeycode;
    uint8_t  _x11KeysymsPerCode;
    uint8_t  _x11ShiftKeycode;
    uint8_t  _x11SpareKeycode;
    uint32_t *_x11Keymap;
    uint32_t _x11KeymapLen;
    uint8_t  _x11LastButtons;
    uint16_t _x11LastX;
    uint16_t _x11LastY;
    BOOL     _x11Connecting;

    /* VNC RFB 3.8 state (double-buffered for atomic tear-free frames) */
    int      _vncSock;
    BOOL     _vncStop;
    uint8_t *_vncBuf;
    uint8_t *_vncBackBuf;
    uint8_t *_vncScratch;
    size_t   _vncScratchCap;
    uint32_t _vncW;
    uint32_t _vncH;
    BOOL     _vncDirty;
    NSLock  *_vncLock;
    CFTimeInterval _lastMoveSendTime;
    uint8_t  _lastSentButtons;

    /* Managed background Xvfb / Xvnc child */
    pid_t    _xServerPid;

    /* Viewport rect (in view points) where framebuffer is drawn aspect-fitted + zoomed */
    CGRect   _contentRect;
    uint8_t  _mouseButtons;
    CGFloat  _zoomScale;
    CGPoint  _panOffset;
    CGFloat  _pinchStartScale;
    CGPoint  _pinchStartOffset;
    CGPoint  _pinchAnchor;
    CGPoint  _twoPanLast;
    CGFloat  _scrollAccumY;
    BOOL     _multiTouchActive;

    /* Switchable mouse mode: Trackpad (relative) vs Touch (direct) */
    BOOL     _trackpadMode;
    CGFloat  _cursorX;
    CGFloat  _cursorY;
    CGPoint  _trackpadLastPt;
    CGPoint  _longDragLastPt;

    /* VNC Keyboard state */
    CGFloat  _keyboardOverlap;
    BOOL     _modCtrl;
    BOOL     _modAlt;
    BOOL     _modSuper;
}
@property (nonatomic, strong, nullable) id<MTLDevice> device;
@property (nonatomic, strong, nullable) id<MTLCommandQueue> queue;
@property (nonatomic, strong, nullable) id<MTLRenderPipelineState> pipeline;
@property (nonatomic, strong, nullable) id<MTLBuffer> fbZeroCopyBuffer;
@property (nonatomic, strong, nullable) id<MTLTexture> fbTexture;
@property (nonatomic, strong) UIView *toolbarView;
@property (nonatomic, strong) UIButton *mouseModeBtn;
@property (nonatomic, strong) UIButton *keyboardBtn;
@property (nonatomic, strong) UIButton *resetZoomBtn;
@property (nonatomic, strong) UIButton *accCtrlBtn;
@property (nonatomic, strong) UIButton *accAltBtn;
@property (nonatomic, strong) UIButton *accSuperBtn;
@property (nonatomic, strong) ILXVNCKeyInputView *keyInputView;
@property (nonatomic, strong) UILabel *statusBadge;
@property (nonatomic, strong) UILabel *overlayLabel;
@property (nonatomic, copy) NSString *hardwareSummary;
@property (nonatomic, assign) ILXDisplaySource activeSource;
@property (nonatomic, strong, nullable) CADisplayLink *displayLink;
@property (nonatomic, strong) dispatch_queue_t vncQueue;
@property (nonatomic, strong) dispatch_queue_t x11InputQueue;
@property (nonatomic, assign) BOOL isViewActive;
@property (nonatomic, strong) UIPinchGestureRecognizer *pinchGR;
@property (nonatomic, strong) UIPanGestureRecognizer *twoPanGR;
@property (nonatomic, weak, nullable) ILXProcessSession *attachedSession;
@end

@implementation ILXMetalCanvasView

+ (Class)layerClass { return [CAMetalLayer class]; }
- (CAMetalLayer *)metalLayer { return (CAMetalLayer *)self.layer; }

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.backgroundColor = [UIColor colorWithRed:0.06 green:0.07 blue:0.11 alpha:1.0];
        _fbFd = -1;
        _x11Sock = -1;
        _vncSock = -1;
        _xServerPid = -1;
        _vncLock = [[NSLock alloc] init];
        _vncQueue = dispatch_queue_create("com.ilinux.vnc", DISPATCH_QUEUE_SERIAL);
        _x11InputQueue = dispatch_queue_create("com.ilinux.x11input", DISPATCH_QUEUE_SERIAL);
        _contentRect = CGRectZero;
        _zoomScale = 1.0;
        _panOffset = CGPointZero;
        _trackpadMode = YES; /* Default to Trackpad relative cursor mode; tap 'Pad' to switch to 'Touch' */

        _device = MTLCreateSystemDefaultDevice();
        if (_device) {
            self.metalLayer.device = _device;
            self.metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            self.metalLayer.framebufferOnly = NO;
            _queue = [_device newCommandQueue];
            [self buildMetalPipeline];
        }

        [self probeHardware];
        [self buildUI];
        [self setupVNCKeyboard];
        [self setupTouchInput];
        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(onVNCKeyboardFrameChange:)
                                                     name:UIKeyboardWillChangeFrameNotification
                                                   object:nil];
    }
    return self;
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [self stopDisplayServices];
    [self unmapXvfb];
    [self disconnectX11Input];
    [self disconnectVNC];
    free(_vncBuf);
    free(_vncBackBuf);
    free(_vncScratch);
    free(_x11Keymap);
}

- (void)buildMetalPipeline {
    NSError *err = nil;
    id<MTLLibrary> lib = [self.device newLibraryWithSource:kMetalQuadShader options:nil error:&err];
    if (!lib) return;
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction   = [lib newFunctionWithName:@"ilx_vs"];
    desc.fragmentFunction = [lib newFunctionWithName:@"ilx_fs"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    self.pipeline = [self.device newRenderPipelineStateWithDescriptor:desc error:&err];
}

- (void)buildUI {
    /* Compact control bar at top of Display / GPU tab */
    UIView *tb = [[UIView alloc] initWithFrame:CGRectZero];
    tb.backgroundColor = [UIColor colorWithRed:0.09 green:0.11 blue:0.17 alpha:0.94];
    tb.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:tb];
    self.toolbarView = tb;

    UIButton *btnXvfb = [self makePillButton:@"X11"   color:[UIColor colorWithRed:0.28 green:0.50 blue:0.88 alpha:1.0] action:@selector(onStartX11)];
    UIButton *btnVnc  = [self makePillButton:@"VNC"   color:[UIColor colorWithRed:0.22 green:0.60 blue:0.46 alpha:1.0] action:@selector(onConnectVNC)];
    UIButton *btnMode = [self makePillButton:@"Pad"   color:[UIColor colorWithRed:0.78 green:0.50 blue:0.18 alpha:1.0] action:@selector(onToggleMouseMode)];
    self.mouseModeBtn = btnMode;
    UIButton *btnKey  = [self makePillButton:@"Key"   color:[UIColor colorWithRed:0.36 green:0.40 blue:0.78 alpha:1.0] action:@selector(onToggleKeyboard)];
    self.keyboardBtn = btnKey;
    UIButton *btnZoom = [self makePillButton:@"1x"    color:[UIColor colorWithRed:0.45 green:0.35 blue:0.78 alpha:1.0] action:@selector(onResetZoom)];
    btnZoom.hidden = YES;
    self.resetZoomBtn = btnZoom;
    UIButton *btnStop = [self makePillButton:@"Stop"  color:[UIColor colorWithWhite:0.24 alpha:1.0] action:@selector(onStopDisplay)];

    UILabel *badge = [[UILabel alloc] initWithFrame:CGRectZero];
    badge.font = [UIFont monospacedSystemFontOfSize:11.0 weight:UIFontWeightMedium];
    badge.textColor = [UIColor colorWithWhite:0.75 alpha:1.0];
    badge.textAlignment = NSTextAlignmentRight;
    badge.adjustsFontSizeToFitWidth = YES;
    badge.minimumScaleFactor = 0.7;
    badge.text = @"Idle";
    badge.translatesAutoresizingMaskIntoConstraints = NO;
    self.statusBadge = badge;

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[btnXvfb, btnVnc, btnMode, btnKey, btnZoom, btnStop, badge]];
    stack.axis = UILayoutConstraintAxisHorizontal;
    stack.spacing = 6.0;
    stack.alignment = UIStackViewAlignmentCenter;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [tb addSubview:stack];

    _overlayLabel = [[UILabel alloc] initWithFrame:CGRectZero];
    _overlayLabel.numberOfLines = 0;
    _overlayLabel.font = [UIFont monospacedSystemFontOfSize:12.5 weight:UIFontWeightRegular];
    _overlayLabel.textColor = [UIColor colorWithRed:0.86 green:0.91 blue:0.98 alpha:1.0];
    _overlayLabel.backgroundColor = [UIColor colorWithRed:0.08 green:0.10 blue:0.16 alpha:0.88];
    _overlayLabel.layer.cornerRadius = 10;
    _overlayLabel.layer.masksToBounds = YES;
    _overlayLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _overlayLabel.text = self.hardwareSummary;
    [self addSubview:_overlayLabel];

    [NSLayoutConstraint activateConstraints:@[
        [tb.topAnchor constraintEqualToAnchor:self.topAnchor],
        [tb.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
        [tb.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
        [tb.heightAnchor constraintEqualToConstant:44.0],

        [stack.leadingAnchor constraintEqualToAnchor:tb.leadingAnchor constant:10.0],
        [stack.trailingAnchor constraintEqualToAnchor:tb.trailingAnchor constant:-10.0],
        [stack.centerYAnchor constraintEqualToAnchor:tb.centerYAnchor],

        [_overlayLabel.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:14.0],
        [_overlayLabel.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-14.0],
        [_overlayLabel.topAnchor constraintEqualToAnchor:tb.bottomAnchor constant:14.0],
    ]];
}

- (UIButton *)makePillButton:(NSString *)title color:(UIColor *)bg action:(SEL)sel {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightSemibold];
    b.backgroundColor = bg;
    b.layer.cornerRadius = 7.0;
    b.contentEdgeInsets = UIEdgeInsetsMake(5, 8, 5, 8);
    [b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
    [b setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    return b;
}

- (void)probeHardware {
    NSString *gpuName = self.device ? self.device.name : @"Unavailable (check Metal entitlements)";
    NSString *mvkPath = [ILXProcessSession bundledMoltenVKPath];
    BOOL mvkOK = NO;
    if (mvkPath) {
        void *h = dlopen(mvkPath.fileSystemRepresentation, RTLD_LAZY);
        if (h) { mvkOK = (dlsym(h, "vk_icdGetInstanceProcAddr") != NULL); dlclose(h); }
    }
    void *hAcc = dlopen("/System/Library/Frameworks/Accelerate.framework/Accelerate", RTLD_LAZY);
    BOOL amxOK = (hAcc && dlsym(hAcc, "cblas_sgemm") != NULL);
    if (hAcc) dlclose(hAcc);

    NSString *guestLibs = [ILXProcessSession bundledGuestLibsPath];
    BOOL vkIcdOK = [[NSFileManager defaultManager] fileExistsAtPath:[guestLibs stringByAppendingPathComponent:@"libilx_vk_icd.so"]];

    self.hardwareSummary = [NSString stringWithFormat:
        @"\n  iLinux Metal Display & GPU Engine\n"
        @"  -----------------------------------\n"
        @"  Metal GPU  : %@\n"
        @"  MoltenVK   : %@\n"
        @"  Vulkan ICD : %@\n"
        @"  AMX / BLAS : %@\n\n"
        @"  Zero-Copy Direct X11 (Recommended, No VNC!):\n"
        @"  1. Tap 'X11' above (or start Xvfb manually):\n"
        @"     Xvfb :0 -screen 0 1920x1080x24 -fbdir /tmp \\\n"
        @"       +extension Composite -listen tcp &\n"
        @"  2. Launch desktop or any GL/GLES app:\n"
        @"     DISPLAY=:0 dbus-run-session startxfce4 &\n"
        @"     es2gears_x11  |  glxgears  |  glxinfo -B\n"
        @"  • Reads /tmp/Xvfb_screen0 via mmap straight to Metal\n"
        @"    with GPU cursor + native X11 XTEST mouse/keyboard!\n\n"
        @"  Optional Remote VNC (:5900):\n"
        @"  • Tap 'VNC' for TigerVNC Xvnc (remote desktop).\n"
        @"  • Pick Resolution & GL/Vulkan backends in Settings.\n",
        gpuName,
        mvkOK ? @"Loaded (iOS arm64)" : (mvkPath ? @"Bundled" : @"Not bundled"),
        vkIcdOK ? @"/ilx/lib/libilx_vk_icd.so" : @"Missing",
        amxOK ? @"Accelerate cblas_sgemm ready" : @"Unavailable"];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat scale = UIScreen.mainScreen.scale;
    self.metalLayer.contentsScale = scale;
    self.metalLayer.drawableSize = CGSizeMake(self.bounds.size.width * scale, self.bounds.size.height * scale);
    if (self.activeSource == ILXDisplaySourceVNC) {
        [_vncLock lock];
        _vncDirty = YES;
        [_vncLock unlock];
    } else if (self.activeSource == ILXDisplaySourceNone) {
        [self renderStatusFrame];
    }
}

#pragma mark - Active Lifecycle & Display Loop

- (void)setActiveDisplay:(BOOL)active {
    self.isViewActive = active;
    if (active) {
        if (!self.displayLink) {
            self.displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(onDisplayTick:)];
            self.displayLink.preferredFramesPerSecond = 60;
            [self.displayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        }
        if (self.activeSource == ILXDisplaySourceVNC && _vncSock >= 0) {
            /* Keep active VNC session — force immediate Metal redraw of cached framebuffer */
            [_vncLock lock];
            _vncDirty = YES;
            [_vncLock unlock];
            self.overlayLabel.hidden = YES;
        } else {
            [self tryAttachXvfbFramebuffer];
            if (self.activeSource == ILXDisplaySourceNone) {
                [self renderStatusFrame];
            }
        }
    } else {
        [self.displayLink invalidate];
        self.displayLink = nil;
        if (self.keyInputView.isFirstResponder) {
            [self.keyInputView resignFirstResponder];
            [self updateKeyboardButtonAppearance:NO];
        }
    }
}

- (void)onDisplayTick:(CADisplayLink *)link {
    (void)link;
    if (!self.isViewActive) return;
    if (self.activeSource == ILXDisplaySourceVNC) {
        [_vncLock lock];
        BOOL dirty = _vncDirty;
        uint32_t w = _vncW, h = _vncH;
        if (dirty && _vncBuf && w > 0 && h > 0) {
            if ([self drawRGBAFramebuffer:_vncBuf width:w height:h bytesPerRow:w * 4]) {
                _vncDirty = NO;
            }
        }
        [_vncLock unlock];
        return;
    }
    /* Auto-detect Xvfb_screen0 or /tmp/ilx_fb0 inside the active rootfs! */
    if (!_fbMap) {
        [self tryAttachXvfbFramebuffer];
    } else if ((++_fbStatCounter % 60u) == 0u) {
        /* Re-attach automatically if user restarted Xvfb with a new resolution */
        NSString *rootfs = [ILXSettings shared].rootfsPath;
        if (rootfs.length) {
            NSString *xwdPath = [rootfs stringByAppendingPathComponent:@"tmp/Xvfb_screen0"];
            struct stat st;
            if (stat(xwdPath.fileSystemRepresentation, &st) == 0 &&
                (st.st_ino != _fbInode || (size_t)st.st_size != _fbMapLen)) {
                [self tryAttachXvfbFramebuffer];
            }
        }
    }
    if (_fbMap && _fbW > 0 && _fbH > 0) {
        self.activeSource = ILXDisplaySourceXvfb;
        self.overlayLabel.hidden = YES;
        if (_x11Sock < 0 && !_x11Connecting) {
            [self connectX11Input];
        }
        const uint8_t *px = (const uint8_t *)_fbMap + _fbPixelOffset;
        [self presentRGBAFramebuffer:px width:_fbW height:_fbH bytesPerRow:_fbStride];
    }
}

#pragma mark - Display Resolution Helper

- (void)desiredDisplayWidth:(int *)outW height:(int *)outH {
    ILXSettings *cfg = [ILXSettings shared];
    BOOL landscape = (self.bounds.size.width > self.bounds.size.height);
    switch (cfg.displayResolution) {
    case ILXDisplayResolution720p:
        *outW = 1280; *outH = 720;
        break;
    case ILXDisplayResolution900p:
        *outW = 1440; *outH = 900;
        break;
    case ILXDisplayResolution1080p:
        *outW = 1920; *outH = 1080;
        break;
    case ILXDisplayResolutionCustom:
        *outW = (int)cfg.customDisplayWidth;
        *outH = (int)cfg.customDisplayHeight;
        break;
    case ILXDisplayResolutionAuto:
    default:
        *outW = landscape ? 1024 : 720;
        *outH = landscape ? 640  : 1080;
        break;
    }
}

#pragma mark - Source A: Zero-Copy Xvfb XWD / Raw Framebuffer

- (void)unmapXvfb {
    self.fbZeroCopyBuffer = nil;
    if (_fbZeroCopy) self.fbTexture = nil;
    _fbZeroCopy = NO;
    if (_fbMap && _fbMap != MAP_FAILED) munmap(_fbMap, _fbMapLen);
    if (_fbFd >= 0) close(_fbFd);
    _fbMap = NULL; _fbMapLen = 0; _fbFd = -1; _fbInode = 0;
    _fbW = 0; _fbH = 0; _fbStride = 0; _fbPixelOffset = 0;
}

- (BOOL)tryAttachXvfbFramebuffer {
    NSString *rootfs = [ILXSettings shared].rootfsPath;
    if (!rootfs.length) return NO;
    NSString *xwdPath = [rootfs stringByAppendingPathComponent:@"tmp/Xvfb_screen0"];
    NSString *rawPath = [rootfs stringByAppendingPathComponent:@"tmp/ilx_fb0"];

    struct stat st;
    NSString *chosen = nil;
    BOOL isRaw = NO;
    if (stat(xwdPath.fileSystemRepresentation, &st) == 0 && st.st_size > 128) {
        chosen = xwdPath;
    } else if (stat(rawPath.fileSystemRepresentation, &st) == 0 && st.st_size > 16) {
        chosen = rawPath; isRaw = YES;
    }
    if (!chosen) return NO;

    int fd = open(chosen.fileSystemRepresentation, O_RDONLY);
    if (fd < 0) return NO;
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { close(fd); return NO; }

    const uint8_t *hdr = (const uint8_t *)m;
    uint32_t w = 0, h = 0, stride = 0;
    size_t pixOff = 0;

    if (isRaw) {
        /* Simple raw framebuffer format: "ILXF" + u32 width + u32 height + u32 stride + BGRA pixels */
        if (memcmp(hdr, "ILXF", 4) != 0) { munmap(m, (size_t)st.st_size); close(fd); return NO; }
        memcpy(&w, hdr + 4, 4);
        memcpy(&h, hdr + 8, 4);
        memcpy(&stride, hdr + 12, 4);
        pixOff = 16;
    } else {
        /* Standard X11 XWD v7 header (all big-endian 32-bit fields):
           [0]=header_size, [4]=file_version(7), [16]=pixmap_width, [20]=pixmap_height,
           [44]=bits_per_pixel(32), [48]=bytes_per_line, [76]=ncolors (each XWDColor=12B) */
        uint32_t hsz = be32(hdr + 0);
        uint32_t ver = be32(hdr + 4);
        w = be32(hdr + 16);
        h = be32(hdr + 20);
        uint32_t bpp = be32(hdr + 44);
        stride = be32(hdr + 48);
        uint32_t ncolors = be32(hdr + 76);
        pixOff = (size_t)hsz + (size_t)ncolors * 12;
        if (ver != 7 || bpp != 32 || w == 0 || h == 0 || w > 4096 || h > 4096 ||
            pixOff + (size_t)stride * h > (size_t)st.st_size) {
            munmap(m, (size_t)st.st_size); close(fd); return NO;
        }
    }

    [self unmapXvfb];
    _fbFd = fd; _fbMap = m; _fbMapLen = (size_t)st.st_size; _fbInode = st.st_ino;
    _fbW = w; _fbH = h; _fbStride = stride; _fbPixelOffset = pixOff;
    if (_cursorX <= 0.0 || _cursorX >= w || _cursorY <= 0.0 || _cursorY >= h) {
        _cursorX = w * 0.5;
        _cursorY = h * 0.5;
    }

    /* Try true zero-copy Metal linear texture backed directly by mmap'd UMA memory! */
    if (self.device) {
        NSUInteger align = [self.device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
        if (align > 0 && (pixOff % align) == 0 && (stride % align) == 0) {
            size_t pageSz = (size_t)getpagesize();
            size_t alignedLen = ((size_t)st.st_size + pageSz - 1) & ~(pageSz - 1);
            id<MTLBuffer> zbuf = [self.device newBufferWithBytesNoCopy:m
                                                                length:alignedLen
                                                               options:MTLResourceStorageModeShared
                                                           deallocator:nil];
            if (zbuf) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:w
                                                                                             height:h
                                                                                          mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> ztex = [zbuf newTextureWithDescriptor:td offset:pixOff bytesPerRow:stride];
                if (ztex) {
                    self.fbZeroCopyBuffer = zbuf;
                    self.fbTexture = ztex;
                    _fbZeroCopy = YES;
                }
            }
        }
    }

    self.activeSource = ILXDisplaySourceXvfb;
    self.overlayLabel.hidden = YES;
    self.statusBadge.text = [NSString stringWithFormat:@"X11 %ux%u%@", w, h, _fbZeroCopy ? @" 0-cp" : @""];
    [self disconnectX11Input];
    [self connectX11Input];
    return YES;
}

#pragma mark - Native X11 XTEST Input Client (Zero VNC!)

- (void)disconnectX11Input {
    int s = _x11Sock;
    _x11Sock = -1;
    _x11TestOpcode = 0;
    _x11LastButtons = 0;
    if (s >= 0) {
        shutdown(s, SHUT_RDWR);
        close(s);
    }
}

- (void)connectX11Input {
    if (_x11Sock >= 0 || _x11Connecting) return;
    _x11Connecting = YES;
    NSString *rootfs = [ILXSettings shared].rootfsPath;
    __weak typeof(self) ws = self;
    dispatch_async(self.x11InputQueue, ^{
        __strong typeof(ws) self = ws;
        if (!self) return;
        int fd = -1;

        /* 1. Try TCP 127.0.0.1:6000 (works with Xvfb -listen tcp & long RootHide paths) */
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof sin);
            sin.sin_family = AF_INET;
            sin.sin_port = htons(6000);
            sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(fd, (struct sockaddr *)&sin, sizeof sin) != 0) {
                close(fd); fd = -1;
            }
        }
        /* 2. Fallback to Unix socket <rootfs>/tmp/.X11-unix/X0 if path fits sun_path */
        if (fd < 0 && rootfs.length > 0) {
            NSString *upath = [rootfs stringByAppendingPathComponent:@"tmp/.X11-unix/X0"];
            const char *cs = upath.fileSystemRepresentation;
            struct sockaddr_un sun;
            if (strlen(cs) < sizeof(sun.sun_path)) {
                fd = socket(AF_UNIX, SOCK_STREAM, 0);
                if (fd >= 0) {
                    memset(&sun, 0, sizeof sun);
                    sun.sun_family = AF_UNIX;
                    strcpy(sun.sun_path, cs);
                    if (connect(fd, (struct sockaddr *)&sun, (socklen_t)sizeof sun) != 0) {
                        close(fd); fd = -1;
                    }
                }
            }
        }
        if (fd < 0) { self->_x11Connecting = NO; return; }

        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        /* X11 little-endian Connection Setup */
        uint8_t setup[12] = { 'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        if (write_full(fd, setup, sizeof setup) < 0) { close(fd); self->_x11Connecting = NO; return; }
        uint8_t shdr[8];
        if (read_full(fd, shdr, 8) < 0 || shdr[0] != 1) { close(fd); self->_x11Connecting = NO; return; }
        size_t extra = (size_t)le16(shdr + 6) * 4;
        uint8_t *body = (uint8_t *)malloc(extra ? extra : 4);
        if (!body || (extra > 0 && read_full(fd, body, extra) < 0)) {
            free(body); close(fd); self->_x11Connecting = NO; return;
        }
        uint32_t rootWin = 0;
        uint8_t minKc = 8, maxKc = 255;
        if (extra >= 32) {
            minKc = body[26];
            maxKc = body[27];
            uint16_t vlen = le16(body + 16);
            uint8_t nfmt = body[21];
            size_t soff = 32 + (((size_t)vlen + 3u) & ~3u) + (size_t)nfmt * 8;
            if (soff + 4 <= extra) rootWin = le32(body + soff);
        }
        free(body);

        /* QueryExtension("XTEST") -> major opcode */
        uint8_t qext[16] = { 98, 0, 4, 0, 5, 0, 0, 0, 'X','T','E','S','T', 0, 0, 0 };
        uint8_t qrep[32];
        if (write_full(fd, qext, sizeof qext) < 0 || read_full(fd, qrep, 32) < 0 ||
            qrep[0] != 1 || qrep[8] == 0) {
            close(fd); self->_x11Connecting = NO; return;
        }
        uint8_t xtestOp = qrep[9];

        /* GetKeyboardMapping(minKc..maxKc) */
        uint8_t kcCount = (maxKc >= minKc) ? (uint8_t)(maxKc - minKc + 1) : 0;
        uint8_t gkm[8] = { 101, 0, 2, 0, minKc, kcCount, 0, 0 };
        uint8_t krep[32];
        uint32_t *kmap = NULL;
        uint32_t klen = 0;
        uint8_t kpk = 0, shiftKc = 50, spareKc = maxKc;
        if (kcCount > 0 && write_full(fd, gkm, sizeof gkm) == (ssize_t)sizeof gkm &&
            read_full(fd, krep, 32) == 32 && krep[0] == 1) {
            kpk = krep[1];
            uint32_t dwords = le32(krep + 4);
            if (dwords > 0 && dwords <= 8192) {
                kmap = (uint32_t *)malloc((size_t)dwords * 4);
                if (kmap && read_full(fd, kmap, (size_t)dwords * 4) == (ssize_t)(dwords * 4)) {
                    klen = dwords;
                    for (uint32_t i = 0; i < kcCount && (i * kpk) < klen; i++) {
                        uint32_t s0 = kmap[i * kpk];
                        uint32_t s1 = (kpk > 1 && i * kpk + 1 < klen) ? kmap[i * kpk + 1] : 0;
                        if (s0 == 0xFFE1) shiftKc = (uint8_t)(minKc + i);
                        if (s0 == 0 && s1 == 0) spareKc = (uint8_t)(minKc + i);
                    }
                } else {
                    free(kmap); kmap = NULL;
                }
            }
        }

        free(self->_x11Keymap);
        self->_x11RootWin       = rootWin;
        self->_x11TestOpcode    = xtestOp;
        self->_x11MinKeycode    = minKc;
        self->_x11MaxKeycode    = maxKc;
        self->_x11KeysymsPerCode = kpk;
        self->_x11ShiftKeycode  = shiftKc;
        self->_x11SpareKeycode  = spareKc;
        self->_x11Keymap        = kmap;
        self->_x11KeymapLen     = klen;
        self->_x11LastButtons   = 0;
        self->_x11Sock          = fd;
        self->_x11Connecting    = NO;
    });
}

static void x11_drain_nonblock(int fd) {
    uint8_t trash[256];
    while (recv(fd, trash, sizeof trash, MSG_DONTWAIT) > 0) {}
}

static int x11_send_fake(int fd, uint8_t opcode, uint8_t type, uint8_t detail,
                         uint32_t rootWin, int16_t rx, int16_t ry) {
    uint8_t req[36];
    memset(req, 0, sizeof req);
    req[0] = opcode;
    req[1] = 2; /* X_XTestFakeInput */
    req[2] = 9; req[3] = 0; /* 9 dwords = 36 bytes */
    req[4] = type;
    req[5] = detail;
    if (type == 6) { /* MotionNotify */
        memcpy(req + 12, &rootWin, 4);
        memcpy(req + 24, &rx, 2);
        memcpy(req + 26, &ry, 2);
    }
    return write_full(fd, req, sizeof req) == (ssize_t)sizeof req ? 0 : -1;
}

- (void)x11SendPointerX:(uint16_t)x y:(uint16_t)y buttons:(uint8_t)buttons {
    __weak typeof(self) ws = self;
    dispatch_async(self.x11InputQueue, ^{
        __strong typeof(ws) self = ws;
        if (!self || self->_x11Sock < 0 || !self->_x11TestOpcode) return;
        int fd = self->_x11Sock;
        uint8_t op = self->_x11TestOpcode;
        x11_drain_nonblock(fd);

        if (x != self->_x11LastX || y != self->_x11LastY || buttons == self->_x11LastButtons) {
            if (x11_send_fake(fd, op, 6 /* MotionNotify */, 0, self->_x11RootWin, (int16_t)x, (int16_t)y) < 0) {
                [self disconnectX11Input];
                return;
            }
            self->_x11LastX = x;
            self->_x11LastY = y;
        }
        uint8_t diff = buttons ^ self->_x11LastButtons;
        if (diff) {
            /* Bitmask matches VNC: bit0=L(1), bit1=M(2), bit2=R(3), bit3=WheelUp(4), bit4=WheelDown(5) */
            for (uint8_t b = 0; b < 5; b++) {
                uint8_t m = (uint8_t)(1u << b);
                if (diff & m) {
                    uint8_t type = (buttons & m) ? 4 /* ButtonPress */ : 5 /* ButtonRelease */;
                    if (x11_send_fake(fd, op, type, (uint8_t)(b + 1), 0, 0, 0) < 0) {
                        [self disconnectX11Input];
                        return;
                    }
                }
            }
            self->_x11LastButtons = buttons;
        }
    });
}

- (void)x11SendKeysym:(uint32_t)keysym down:(BOOL)down {
    __weak typeof(self) ws = self;
    dispatch_async(self.x11InputQueue, ^{
        __strong typeof(ws) self = ws;
        if (!self || self->_x11Sock < 0 || !self->_x11TestOpcode) return;
        int fd = self->_x11Sock;
        uint8_t op = self->_x11TestOpcode;
        x11_drain_nonblock(fd);

        uint8_t kc = 0;
        BOOL needShift = NO;
        uint8_t kpk = self->_x11KeysymsPerCode;
        uint8_t minKc = self->_x11MinKeycode;
        uint32_t ncodes = (kpk > 0) ? (self->_x11KeymapLen / kpk) : 0;

        /* 1. Search unshifted column 0 first */
        for (uint32_t i = 0; i < ncodes && !kc; i++) {
            if (self->_x11Keymap[i * kpk] == keysym) {
                kc = (uint8_t)(minKc + i);
            }
        }
        /* 2. Search shifted column 1 (plus X11 implicit lowercase -> uppercase) */
        if (!kc) {
            for (uint32_t i = 0; i < ncodes && !kc; i++) {
                uint32_t s0 = self->_x11Keymap[i * kpk];
                uint32_t s1 = (kpk > 1) ? self->_x11Keymap[i * kpk + 1] : 0;
                if (s1 == keysym || (s1 == 0 && s0 >= 'a' && s0 <= 'z' && (s0 - 32) == keysym)) {
                    kc = (uint8_t)(minKc + i);
                    needShift = YES;
                }
            }
        }
        /* 3. Dynamic Unicode / Chinese / unmapped keysym via ChangeKeyboardMapping */
        if (!kc && self->_x11SpareKeycode) {
            kc = self->_x11SpareKeycode;
            if (down) {
                uint8_t ckm[12] = { 100, 1, 3, 0, kc, 1, 0, 0, 0, 0, 0, 0 };
                memcpy(ckm + 8, &keysym, 4);
                (void)write_full(fd, ckm, sizeof ckm);
            }
        }
        if (!kc) return;

        if (down) {
            if (needShift && self->_x11ShiftKeycode)
                x11_send_fake(fd, op, 2 /* KeyPress */, self->_x11ShiftKeycode, 0, 0, 0);
            x11_send_fake(fd, op, 2 /* KeyPress */, kc, 0, 0, 0);
        } else {
            x11_send_fake(fd, op, 3 /* KeyRelease */, kc, 0, 0, 0);
            if (needShift && self->_x11ShiftKeycode)
                x11_send_fake(fd, op, 3 /* KeyRelease */, self->_x11ShiftKeycode, 0, 0, 0);
        }
    });
}

#pragma mark - One-Tap Xvfb Launcher (Zero-Copy Direct-to-Metal!)

- (void)onStartX11 {
    [self disconnectVNC];
    [self disconnectX11Input];
    NSString *rootfs = [ILXSettings shared].rootfsPath;
    NSString *helper = [ILXProcessSession bundledHelperPath];
    NSFileManager *fm = [NSFileManager defaultManager];

    NSString *xvfbGuest = nil;
    for (NSString *cand in @[@"/usr/bin/Xvfb", @"/bin/Xvfb", @"/usr/local/bin/Xvfb"]) {
        if ([fm fileExistsAtPath:[rootfs stringByAppendingPathComponent:[cand substringFromIndex:1]]]) {
            xvfbGuest = cand; break;
        }
    }
    if (!xvfbGuest) {
        self.statusBadge.text = @"Xvfb not installed";
        self.overlayLabel.hidden = NO;
        self.overlayLabel.text = [NSString stringWithFormat:
            @"\n  Xvfb binary not found in rootfs!\n\n"
            @"  Switch to Terminal and install it first:\n"
            @"   • Alpine: apk add xvfb mesa-demos xeyes\n"
            @"   • Debian: apt update && apt install -y xvfb mesa-utils\n\n"
            @"  Then come back and tap 'X11' again!\n"];
        return;
    }

    if (_xServerPid > 0) { kill(_xServerPid, SIGTERM); usleep(30000); _xServerPid = -1; }
    [self unmapXvfb];

    /* Clean stale X0 lock/socket/fb so Xvfb starts cleanly at new resolution */
    unlink([rootfs stringByAppendingPathComponent:@"tmp/.X0-lock"].fileSystemRepresentation);
    unlink([rootfs stringByAppendingPathComponent:@"tmp/.X11-unix/X0"].fileSystemRepresentation);
    unlink([rootfs stringByAppendingPathComponent:@"tmp/Xvfb_screen0"].fileSystemRepresentation);
    mkdir([rootfs stringByAppendingPathComponent:@"tmp/.X11-unix"].fileSystemRepresentation, 0777);

    int rw = 1024, rh = 640;
    [self desiredDisplayWidth:&rw height:&rh];
    NSString *geom = [NSString stringWithFormat:@"%dx%dx24", rw, rh];

    ILXSettings *cfg = [ILXSettings shared];
    NSMutableArray<NSString *> *envArr = [NSMutableArray arrayWithObjects:
        [NSString stringWithFormat:@"ILX_ROOT=%@", rootfs],
        [NSString stringWithFormat:@"ILX_LIBS=%@", [ILXProcessSession bundledGuestLibsPath]],
        [NSString stringWithFormat:@"ILX_MEM_LIMIT_MB=%ld", (long)cfg.memoryLimitMB],
        @"ILX_NO_SHARE_CWD=1",
        @"ILX_HOME=/root",
        @"ILX_NO_X18_PROBE=1",
        @"HOME=/root",
        @"TMPDIR=/tmp",
        nil];
    if (cfg.vulkanBackend == ILXVulkanBackendMoltenVK) {
        [envArr addObject:@"VK_ICD_FILENAMES=/ilx/lib/ilx_vk_icd.json"];
        [envArr addObject:@"MVK_CONFIG_USE_METAL_PRIVATE_API=1"];
        [envArr addObject:(cfg.verboseLog ? @"MVK_CONFIG_LOG_LEVEL=3" : @"MVK_CONFIG_LOG_LEVEL=1")];
        NSString *mvk = [ILXProcessSession bundledMoltenVKPath];
        if (mvk.length) [envArr addObject:[NSString stringWithFormat:@"ILX_VULKAN_ICD=%@", mvk]];
    }

    const char *argv[] = {
        helper.fileSystemRepresentation,
        xvfbGuest.UTF8String,
        ":0", "-screen", "0", geom.UTF8String,
        "-fbdir", "/tmp",
        "+extension", "Composite", "+extension", "GLX", "+render",
        "-listen", "tcp", "-noreset",
        NULL
    };
    const char **envp = (const char **)calloc(envArr.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < envArr.count; i++) envp[i] = envArr[i].UTF8String;

    pid_t pid = -1;
    int rc = posix_spawn(&pid, helper.fileSystemRepresentation, NULL, NULL,
                         (char *const *)argv, (char *const *)envp);
    free(envp);
    if (rc == 0 && pid > 0) {
        _xServerPid = pid;
        self.attachedSession.protectedDisplayPid = pid;
        self.statusBadge.text = [NSString stringWithFormat:@"Starting X11 (%dx%d)...", rw, rh];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.7 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self tryAttachXvfbFramebuffer];
        });
    } else {
        self.statusBadge.text = [NSString stringWithFormat:@"spawn err %d", rc];
    }
}

#pragma mark - Source B: Built-in Native RFB 3.8 VNC Client (127.0.0.1:5900)

- (void)onConnectVNC {
    [self disconnectVNC];
    [self disconnectX11Input];
    [self unmapXvfb];
    self.statusBadge.text = @"Connecting VNC :5900...";
    _vncStop = NO;
    __weak typeof(self) ws = self;
    dispatch_async(self.vncQueue, ^{
        [ws runVNCLoopHost:@"127.0.0.1" port:5900];
    });
}

- (void)disconnectVNC {
    _vncStop = YES;
    if (_vncSock >= 0) {
        shutdown(_vncSock, SHUT_RDWR);
        close(_vncSock);
        _vncSock = -1;
    }
    if (self.activeSource == ILXDisplaySourceVNC) {
        self.activeSource = ILXDisplaySourceNone;
    }
}

- (void)runVNCLoopHost:(NSString *)host port:(uint16_t)port {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    inet_pton(AF_INET, host.UTF8String, &sin.sin_addr);

    if (connect(s, (struct sockaddr *)&sin, sizeof sin) != 0) {
        close(s);
        dispatch_async(dispatch_get_main_queue(), ^{
            /* If Xvnc is installed in rootfs, offer/auto-start it with -extension Composite! */
            NSString *rootfs = [ILXSettings shared].rootfsPath;
            NSString *xvncGuest = nil;
            NSFileManager *fm = [NSFileManager defaultManager];
            for (NSString *cand in @[@"/usr/bin/Xvnc", @"/bin/Xvnc", @"/usr/local/bin/Xvnc"]) {
                if ([fm fileExistsAtPath:[rootfs stringByAppendingPathComponent:[cand substringFromIndex:1]]]) {
                    xvncGuest = cand; break;
                }
            }
            if (xvncGuest && self->_xServerPid <= 0) {
                [self spawnManagedXvnc:xvncGuest];
                return;
            }
            self.statusBadge.text = @"VNC :5900 offline";
            self.overlayLabel.hidden = NO;
            self.overlayLabel.text = self.hardwareSummary;
        });
        return;
    }
    _vncSock = s;
    {
        int one = 1;
        (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int rbuf = 512 * 1024;
        (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof rbuf);
    }

    /* RFB 3.3 / 3.7 / 3.8 Handshake */
    NSString *failReason = @"VNC Disconnected";
    char ver[13] = {0};
    if (read_full(s, ver, 12) < 0) { failReason = @"VNC banner failed"; goto fail; }
    int srvMinor = (ver[8] == '0' && ver[9] == '0') ? (ver[10] - '0') : 8;
    if (srvMinor >= 8) {
        if (write_full(s, "RFB 003.008\n", 12) < 0) { failReason = @"VNC write failed"; goto fail; }
        uint8_t nsec = 0;
        if (read_full(s, &nsec, 1) < 0 || nsec == 0) { failReason = @"VNC no auth types"; goto fail; }
        uint8_t secTypes[256];
        if (read_full(s, secTypes, nsec) < 0) { failReason = @"VNC auth read failed"; goto fail; }
        BOOL hasNone = NO;
        for (int i = 0; i < nsec; i++) if (secTypes[i] == 1) hasNone = YES;
        if (!hasNone) { failReason = @"VNC needs -SecurityTypes None"; goto fail; }
        uint8_t pickNone = 1;
        if (write_full(s, &pickNone, 1) < 0) { failReason = @"VNC auth select failed"; goto fail; }
        uint8_t secRes[4];
        if (read_full(s, secRes, 4) < 0 || be32(secRes) != 0) { failReason = @"VNC auth rejected"; goto fail; }
    } else {
        if (write_full(s, "RFB 003.003\n", 12) < 0) { failReason = @"VNC write failed"; goto fail; }
        uint8_t sec33[4];
        if (read_full(s, sec33, 4) < 0) { failReason = @"VNC auth read failed"; goto fail; }
        if (be32(sec33) != 1) { failReason = @"VNC needs -SecurityTypes None"; goto fail; }
    }

    /* ClientInit (shared=1) + ServerInit */
    uint8_t shared = 1;
    if (write_full(s, &shared, 1) < 0) goto fail;
    uint8_t sinit[24];
    if (read_full(s, sinit, 24) < 0) goto fail;
    uint16_t fw = be16(sinit + 0);
    uint16_t fh = be16(sinit + 2);
    uint32_t nameLen = be32(sinit + 20);
    if (nameLen > 0 && nameLen < 4096) {
        uint8_t *nb = (uint8_t *)malloc(nameLen);
        if (nb) { (void)read_full(s, nb, nameLen); free(nb); }
    }
    if (fw == 0 || fh == 0 || fw > 4096 || fh > 4096) goto fail;

    /* SetPixelFormat: 32bpp little-endian BGRA matching Metal MTLPixelFormatBGRA8Unorm! */
    uint8_t spf[20] = {
        0, 0, 0, 0,
        32, 24, 0, 1,            /* bpp=32, depth=24, big_endian=0, true_color=1 */
        0, 255, 0, 255, 0, 255,  /* r/g/b max = 255 */
        16, 8, 0,                /* rshift=16, gshift=8, bshift=0 -> BGRA! */
        0, 0, 0
    };
    if (write_full(s, spf, 20) < 0) goto fail;

    /* SetEncodings: Raw (0) + CopyRect (1) */
    uint8_t senc[12] = { 2, 0, 0, 2,  0,0,0,0,  0,0,0,1 };
    if (write_full(s, senc, 12) < 0) goto fail;

    [_vncLock lock];
    free(_vncBuf);
    free(_vncBackBuf);
    _vncBuf     = (uint8_t *)calloc((size_t)fw * fh * 4, 1);
    _vncBackBuf = (uint8_t *)calloc((size_t)fw * fh * 4, 1);
    _vncW = fw; _vncH = fh; _vncDirty = YES;
    _cursorX = fw * 0.5;
    _cursorY = fh * 0.5;
    [_vncLock unlock];
    uint32_t backW = fw, backH = fh;

    {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.activeSource = ILXDisplaySourceVNC;
            self.overlayLabel.hidden = YES;
            self.statusBadge.text = [NSString stringWithFormat:@"VNC %ux%u", fw, fh];
            [_vncLock lock];
            _vncDirty = YES;
            [_vncLock unlock];
        });
    }

    /* Request full initial frame */
    uint8_t req[10] = { 3, 0, 0, 0, 0, 0, (uint8_t)(fw >> 8), (uint8_t)(fw & 0xFF), (uint8_t)(fh >> 8), (uint8_t)(fh & 0xFF) };
    if (write_full(s, req, 10) < 0) goto fail;

    while (!_vncStop) {
        uint8_t msgType = 0;
        if (read_full(s, &msgType, 1) < 0) break;
        if (msgType == 0) {
            /* FramebufferUpdate: decode ALL nrects into _vncBackBuf off-lock,
               then atomically commit the completed frame into _vncBuf so
               CADisplayLink NEVER renders a half-updated frame (zero ghosting!). */
            uint8_t hdr[3];
            if (read_full(s, hdr, 3) < 0) break;
            uint16_t nrects = be16(hdr + 1);
            BOOL frameModified = NO;
            uint32_t dirtyMinY = backH, dirtyMaxY = 0;
            for (uint16_t r = 0; r < nrects; r++) {
                uint8_t rh[12];
                if (read_full(s, rh, 12) < 0) goto fail;
                uint16_t rx = be16(rh + 0), ry = be16(rh + 2);
                uint16_t rw = be16(rh + 4), rhg = be16(rh + 6);
                uint32_t enc = be32(rh + 8);
                if (enc == 0) { /* Raw */
                    if (rw == 0 || rhg == 0) continue;
                    size_t rowBytes = (size_t)rw * 4;
                    size_t need = rowBytes * rhg;
                    if (need > _vncScratchCap) {
                        uint8_t *ns = (uint8_t *)realloc(_vncScratch, need);
                        if (!ns) goto fail;
                        _vncScratch = ns;
                        _vncScratchCap = need;
                    }
                    if (read_full(s, _vncScratch, need) < 0) goto fail;
                    if (_vncBackBuf && rx + rw <= backW && ry + rhg <= backH) {
                        if (rx == 0 && rw == backW) {
                            memcpy(_vncBackBuf + (size_t)ry * backW * 4, _vncScratch, need);
                        } else {
                            for (uint16_t y = 0; y < rhg; y++) {
                                memcpy(_vncBackBuf + ((size_t)(ry + y) * backW + rx) * 4,
                                       _vncScratch + y * rowBytes, rowBytes);
                            }
                        }
                        if (ry < dirtyMinY) dirtyMinY = ry;
                        if ((uint32_t)(ry + rhg) > dirtyMaxY) dirtyMaxY = (uint32_t)(ry + rhg);
                        frameModified = YES;
                    }
                } else if (enc == 1) { /* CopyRect */
                    uint8_t src[4];
                    if (read_full(s, src, 4) < 0) goto fail;
                    uint16_t sx = be16(src + 0), sy = be16(src + 2);
                    if (_vncBackBuf && rw > 0 && rhg > 0 &&
                        sx + rw <= backW && sy + rhg <= backH &&
                        rx + rw <= backW && ry + rhg <= backH) {
                        size_t rowBytes = (size_t)rw * 4;
                        size_t need = rowBytes * rhg;
                        if (need > _vncScratchCap) {
                            uint8_t *ns = (uint8_t *)realloc(_vncScratch, need);
                            if (!ns) goto fail;
                            _vncScratch = ns;
                            _vncScratchCap = need;
                        }
                        for (uint16_t y = 0; y < rhg; y++)
                            memcpy(_vncScratch + (size_t)y * rowBytes,
                                   _vncBackBuf + ((size_t)(sy + y) * backW + sx) * 4, rowBytes);
                        for (uint16_t y = 0; y < rhg; y++)
                            memcpy(_vncBackBuf + ((size_t)(ry + y) * backW + rx) * 4,
                                   _vncScratch + (size_t)y * rowBytes, rowBytes);
                        if (ry < dirtyMinY) dirtyMinY = ry;
                        if ((uint32_t)(ry + rhg) > dirtyMaxY) dirtyMaxY = (uint32_t)(ry + rhg);
                        frameModified = YES;
                    }
                } else if (enc == 0xFFFFFF21U) { /* DesktopSize pseudo-encoding */
                    if (rw > 0 && rhg > 0 && rw <= 4096 && rhg <= 4096) {
                        [_vncLock lock];
                        free(_vncBuf);
                        free(_vncBackBuf);
                        _vncBuf     = (uint8_t *)calloc((size_t)rw * rhg * 4, 1);
                        _vncBackBuf = (uint8_t *)calloc((size_t)rw * rhg * 4, 1);
                        _vncW = rw; _vncH = rhg; _vncDirty = YES;
                        [_vncLock unlock];
                        backW = rw; backH = rhg;
                        frameModified = NO;
                        dirtyMinY = backH; dirtyMaxY = 0;
                        req[6] = (uint8_t)(rw >> 8); req[7] = (uint8_t)(rw & 0xFF);
                        req[8] = (uint8_t)(rhg >> 8); req[9] = (uint8_t)(rhg & 0xFF);
                        dispatch_async(dispatch_get_main_queue(), ^{
                            self.statusBadge.text = [NSString stringWithFormat:@"VNC %ux%u", rw, rhg];
                        });
                    }
                } else {
                    failReason = [NSString stringWithFormat:@"VNC enc 0x%x", enc];
                    goto fail;
                }
            }
            if (frameModified && _vncBackBuf && dirtyMaxY > dirtyMinY) {
                size_t off = (size_t)dirtyMinY * backW * 4;
                size_t len = (size_t)(dirtyMaxY - dirtyMinY) * backW * 4;
                [_vncLock lock];
                if (_vncBuf && _vncW == backW && _vncH == backH) {
                    memcpy(_vncBuf + off, _vncBackBuf + off, len);
                    _vncDirty = YES;
                }
                [_vncLock unlock];
            }
            /* Request next incremental update */
            req[1] = 1;
            if (write_full(s, req, 10) < 0) break;
        } else if (msgType == 1) {
            /* SetColourMapEntries - skip */
            uint8_t cm[5];
            if (read_full(s, cm, 5) < 0) break;
            uint32_t ncols = be16(cm + 3);
            uint8_t junk[256];
            uint32_t rem = ncols * 6;
            while (rem > 0) {
                uint32_t step = rem > 256 ? 256 : rem;
                if (read_full(s, junk, step) < 0) goto fail;
                rem -= step;
            }
        } else if (msgType == 2) {
            /* Bell - ignore */
        } else if (msgType == 3) {
            /* ServerCutText - skip */
            uint8_t ch[7];
            if (read_full(s, ch, 7) < 0) break;
            uint32_t clen = be32(ch + 3);
            uint8_t junk[256];
            while (clen > 0) {
                uint32_t step = clen > 256 ? 256 : clen;
                if (read_full(s, junk, step) < 0) goto fail;
                clen -= step;
            }
        } else {
            break;
        }
    }

fail:
    if (_vncSock == s) _vncSock = -1;
    close(s);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.activeSource == ILXDisplaySourceVNC || !self.activeSource) {
            self.activeSource = ILXDisplaySourceNone;
            self.statusBadge.text = failReason;
            self.overlayLabel.hidden = NO;
            [self renderStatusFrame];
        }
    });
}

- (uint32_t)activeFBWidth {
    return (self.activeSource == ILXDisplaySourceXvfb) ? _fbW : _vncW;
}
- (uint32_t)activeFBHeight {
    return (self.activeSource == ILXDisplaySourceXvfb) ? _fbH : _vncH;
}

- (void)sendVNCPointerX:(uint16_t)x y:(uint16_t)y buttons:(uint8_t)buttons force:(BOOL)force {
    /* Coalesce intermediate pure move events, but NEVER drop button changes or forced end-of-drag syncs! */
    CFTimeInterval now = CACurrentMediaTime();
    CFTimeInterval minInterval = (self.activeSource == ILXDisplaySourceXvfb) ? 0.004 : 0.012;
    if (!force && buttons == _lastSentButtons && (now - _lastMoveSendTime) < minInterval) return;
    _lastMoveSendTime = now;
    _lastSentButtons = buttons;

    if (self.activeSource == ILXDisplaySourceXvfb) {
        [self x11SendPointerX:x y:y buttons:buttons];
        return;
    }
    int s = _vncSock;
    if (s < 0 || self.activeSource != ILXDisplaySourceVNC) return;
    uint8_t pkt[6] = { 5, buttons, (uint8_t)(x >> 8), (uint8_t)(x & 0xFF), (uint8_t)(y >> 8), (uint8_t)(y & 0xFF) };
    (void)send(s, pkt, 6, MSG_DONTWAIT);
}

- (void)sendVNCPointerX:(uint16_t)x y:(uint16_t)y buttons:(uint8_t)buttons {
    [self sendVNCPointerX:x y:y buttons:buttons force:NO];
}

- (void)sendVNCKeysym:(uint32_t)keysym down:(BOOL)down {
    if (self.activeSource == ILXDisplaySourceXvfb) {
        [self x11SendKeysym:keysym down:down];
        return;
    }
    int s = _vncSock;
    if (s < 0 || self.activeSource != ILXDisplaySourceVNC) return;
    uint8_t pkt[8] = {
        4, (uint8_t)(down ? 1 : 0), 0, 0,
        (uint8_t)((keysym >> 24) & 0xFF),
        (uint8_t)((keysym >> 16) & 0xFF),
        (uint8_t)((keysym >> 8)  & 0xFF),
        (uint8_t)(keysym & 0xFF)
    };
    (void)send(s, pkt, 8, MSG_DONTWAIT);
}

- (void)sendVNCKeyTap:(uint32_t)keysym {
    BOOL c = _modCtrl, a = _modAlt, sp = _modSuper;
    if (c)  [self sendVNCKeysym:0xFFE3 down:YES]; /* Control_L */
    if (a)  [self sendVNCKeysym:0xFFE9 down:YES]; /* Alt_L */
    if (sp) [self sendVNCKeysym:0xFFEB down:YES]; /* Super_L */
    [self sendVNCKeysym:keysym down:YES];
    [self sendVNCKeysym:keysym down:NO];
    if (sp) [self sendVNCKeysym:0xFFEB down:NO];
    if (a)  [self sendVNCKeysym:0xFFE9 down:NO];
    if (c)  [self sendVNCKeysym:0xFFE3 down:NO];
    if (c || a || sp) {
        _modCtrl = NO; _modAlt = NO; _modSuper = NO;
        [self refreshModifierButtons];
    }
}

#pragma mark - VNC Keyboard & Special Key Bar

- (void)setupVNCKeyboard {
    ILXVNCKeyInputView *kv = [[ILXVNCKeyInputView alloc] initWithFrame:CGRectMake(0, 0, 1, 1)];
    kv.hidden = YES;
    [self addSubview:kv];
    self.keyInputView = kv;

    __weak typeof(self) ws = self;
    kv.onInsertText = ^(NSString *text) {
        __strong typeof(ws) s = ws;
        if (!s || !text.length) return;
        NSUInteger len = text.length;
        for (NSUInteger i = 0; i < len; ) {
            UTF32Char cp = 0;
            unichar c = [text characterAtIndex:i];
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len) {
                unichar lo = [text characterAtIndex:i + 1];
                cp = 0x10000 + (((UTF32Char)(c - 0xD800) << 10) | (UTF32Char)(lo - 0xDC00));
                i += 2;
            } else {
                cp = c;
                i += 1;
            }
            if (cp == '\n' || cp == '\r') {
                [s sendVNCKeyTap:0xFF0D]; /* Return */
            } else if (cp == '\t') {
                [s sendVNCKeyTap:0xFF09]; /* Tab */
            } else if (cp >= 0x20 && cp <= 0x7E) {
                [s sendVNCKeyTap:(uint32_t)cp];
            } else if (cp >= 0x100) {
                /* Standard X11/RFB Unicode keysym */
                [s sendVNCKeyTap:(0x01000000U | (uint32_t)cp)];
            }
        }
    };
    kv.onDeleteBackward = ^{
        [ws sendVNCKeyTap:0xFF08]; /* BackSpace */
    };

    /* Input accessory bar with Esc, Tab, Ctrl, Alt, Win, Arrows, Enter, Del, Hide */
    UIView *bar = [[UIView alloc] initWithFrame:CGRectMake(0, 0, UIScreen.mainScreen.bounds.size.width, 40.0)];
    bar.backgroundColor = [UIColor colorWithRed:0.10 green:0.12 blue:0.18 alpha:1.0];

    UIScrollView *sv = [[UIScrollView alloc] initWithFrame:bar.bounds];
    sv.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    sv.showsHorizontalScrollIndicator = NO;
    [bar addSubview:sv];

    NSArray<NSDictionary *> *items = @[
        @{@"t": @"Esc",   @"k": @(0xFF1B)},
        @{@"t": @"Tab",   @"k": @(0xFF09)},
        @{@"t": @"Ctrl",  @"m": @(1)},
        @{@"t": @"Alt",   @"m": @(2)},
        @{@"t": @"Win",   @"m": @(3)},
        @{@"t": @"←",     @"k": @(0xFF51)},
        @{@"t": @"↓",     @"k": @(0xFF54)},
        @{@"t": @"↑",     @"k": @(0xFF52)},
        @{@"t": @"→",     @"k": @(0xFF53)},
        @{@"t": @"Enter", @"k": @(0xFF0D)},
        @{@"t": @"Del",   @"k": @(0xFFFF)},
        @{@"t": @"Hide",  @"h": @(1)},
    ];

    CGFloat x = 6.0;
    for (NSDictionary *it in items) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        [b setTitle:it[@"t"] forState:UIControlStateNormal];
        [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        b.titleLabel.font = [UIFont monospacedSystemFontOfSize:13.0 weight:UIFontWeightSemibold];
        b.backgroundColor = [UIColor colorWithRed:0.18 green:0.21 blue:0.30 alpha:1.0];
        b.layer.cornerRadius = 6.0;
        CGSize sz = [b sizeThatFits:CGSizeMake(100, 30)];
        CGFloat bw = MAX(38.0, sz.width + 14.0);
        b.frame = CGRectMake(x, 5.0, bw, 30.0);
        x += bw + 5.0;

        if (it[@"m"]) {
            b.tag = [it[@"m"] integerValue];
            [b addTarget:self action:@selector(onAccModifier:) forControlEvents:UIControlEventTouchUpInside];
            if (b.tag == 1) self.accCtrlBtn = b;
            else if (b.tag == 2) self.accAltBtn = b;
            else if (b.tag == 3) self.accSuperBtn = b;
        } else if (it[@"h"]) {
            b.backgroundColor = [UIColor colorWithRed:0.42 green:0.24 blue:0.28 alpha:1.0];
            [b addTarget:self action:@selector(onToggleKeyboard) forControlEvents:UIControlEventTouchUpInside];
        } else {
            b.tag = [it[@"k"] integerValue];
            [b addTarget:self action:@selector(onAccKeyTap:) forControlEvents:UIControlEventTouchUpInside];
        }
        [sv addSubview:b];
    }
    sv.contentSize = CGSizeMake(x + 4.0, 40.0);
    kv.customAccessoryView = bar;
}

- (void)refreshModifierButtons {
    UIColor *offBg = [UIColor colorWithRed:0.18 green:0.21 blue:0.30 alpha:1.0];
    UIColor *onBg  = [UIColor colorWithRed:0.30 green:0.54 blue:0.95 alpha:1.0];
    self.accCtrlBtn.backgroundColor  = _modCtrl  ? onBg : offBg;
    self.accAltBtn.backgroundColor   = _modAlt   ? onBg : offBg;
    self.accSuperBtn.backgroundColor = _modSuper ? onBg : offBg;
}

- (void)onAccModifier:(UIButton *)btn {
    if (btn.tag == 1)      _modCtrl  = !_modCtrl;
    else if (btn.tag == 2) _modAlt   = !_modAlt;
    else if (btn.tag == 3) _modSuper = !_modSuper;
    [self refreshModifierButtons];
}

- (void)onAccKeyTap:(UIButton *)btn {
    [self sendVNCKeyTap:(uint32_t)btn.tag];
}

- (void)updateKeyboardButtonAppearance:(BOOL)open {
    self.keyboardBtn.backgroundColor = open
        ? [UIColor colorWithRed:0.48 green:0.56 blue:0.96 alpha:1.0]
        : [UIColor colorWithRed:0.36 green:0.40 blue:0.78 alpha:1.0];
}

- (void)onToggleKeyboard {
    if (self.keyInputView.isFirstResponder) {
        [self.keyInputView resignFirstResponder];
        [self updateKeyboardButtonAppearance:NO];
    } else {
        [self.keyInputView becomeFirstResponder];
        [self updateKeyboardButtonAppearance:YES];
    }
}

- (void)onToggleMouseMode {
    _trackpadMode = !_trackpadMode;
    if (_trackpadMode) {
        [self.mouseModeBtn setTitle:@"Pad" forState:UIControlStateNormal];
        self.mouseModeBtn.backgroundColor = [UIColor colorWithRed:0.78 green:0.50 blue:0.18 alpha:1.0];
    } else {
        [self.mouseModeBtn setTitle:@"Touch" forState:UIControlStateNormal];
        self.mouseModeBtn.backgroundColor = [UIColor colorWithRed:0.18 green:0.56 blue:0.68 alpha:1.0];
    }
}

- (void)onVNCKeyboardFrameChange:(NSNotification *)note {
    if (!self.isViewActive) {
        _keyboardOverlap = 0.0;
        return;
    }
    CGRect endFrame = [note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    CGRect local = [self convertRect:endFrame fromView:nil];
    _keyboardOverlap = MAX(0.0, CGRectGetMaxY(self.bounds) - local.origin.y);
    [self markDisplayNeedsRedraw];
}

#pragma mark - Touch-to-Mouse / Trackpad Input & Pinch-to-Zoom (VNC / X11)

- (void)setupTouchInput {
    UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasTap:)];
    tap.delegate = self;
    [self addGestureRecognizer:tap];

    UITapGestureRecognizer *rightTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasRightTap:)];
    rightTap.numberOfTouchesRequired = 2;
    rightTap.delegate = self;
    [self addGestureRecognizer:rightTap];

    UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasPan:)];
    pan.minimumNumberOfTouches = 1;
    pan.maximumNumberOfTouches = 1;
    pan.delegate = self;
    [self addGestureRecognizer:pan];

    /* Trackpad long-press + drag = left-button hold & drag (move windows / select text) */
    UILongPressGestureRecognizer *longDrag = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasLongPressDrag:)];
    longDrag.minimumPressDuration = 0.25;
    longDrag.allowableMovement = 18.0;
    longDrag.delegate = self;
    [self addGestureRecognizer:longDrag];

    UIPinchGestureRecognizer *pinch = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasPinch:)];
    pinch.delegate = self;
    [self addGestureRecognizer:pinch];
    self.pinchGR = pinch;

    UIPanGestureRecognizer *twoPan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(onCanvasTwoFingerPan:)];
    twoPan.minimumNumberOfTouches = 2;
    twoPan.maximumNumberOfTouches = 2;
    twoPan.delegate = self;
    [self addGestureRecognizer:twoPan];
    self.twoPanGR = twoPan;
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gr shouldReceiveTouch:(UITouch *)touch {
    /* Don't steal taps on the top toolbar buttons */
    CGPoint pt = [touch locationInView:self];
    if (pt.y <= 44.0) return NO;
    return YES;
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)a shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)b {
    if ((a == self.pinchGR && b == self.twoPanGR) ||
        (a == self.twoPanGR && b == self.pinchGR)) {
        return YES;
    }
    return NO;
}

- (void)markDisplayNeedsRedraw {
    if (self.activeSource == ILXDisplaySourceVNC) {
        [_vncLock lock];
        _vncDirty = YES;
        [_vncLock unlock];
    }
    if (_zoomScale > 1.02) {
        self.resetZoomBtn.hidden = NO;
        [self.resetZoomBtn setTitle:[NSString stringWithFormat:@"%.1fx", _zoomScale] forState:UIControlStateNormal];
    } else {
        self.resetZoomBtn.hidden = YES;
    }
}

- (void)onResetZoom {
    _zoomScale = 1.0;
    _panOffset = CGPointZero;
    [self markDisplayNeedsRedraw];
}

- (void)onCanvasPinch:(UIPinchGestureRecognizer *)gr {
    if (self.activeSource == ILXDisplaySourceNone) return;
    CGFloat topBarH = 44.0;
    CGFloat vw = MAX(1.0, self.bounds.size.width);
    CGFloat vh = MAX(1.0, self.bounds.size.height);
    CGFloat availH = MAX(1.0, vh - topBarH);
    CGPoint center = CGPointMake(vw * 0.5, topBarH + availH * 0.5);

    if (gr.state == UIGestureRecognizerStateBegan) {
        _multiTouchActive = YES;
        _pinchStartScale = _zoomScale;
        _pinchStartOffset = _panOffset;
        _pinchAnchor = [gr locationInView:self];
    } else if (gr.state == UIGestureRecognizerStateChanged) {
        CGFloat newScale = MAX(1.0, MIN(5.0, _pinchStartScale * gr.scale));
        CGFloat ratio = newScale / MAX(0.01, _pinchStartScale);
        /* Keep the focal point under the user's fingers while zooming */
        CGFloat dx = _pinchAnchor.x - center.x;
        CGFloat dy = _pinchAnchor.y - center.y;
        _zoomScale = newScale;
        _panOffset.x = _pinchStartOffset.x * ratio + dx * (1.0 - ratio);
        _panOffset.y = _pinchStartOffset.y * ratio + dy * (1.0 - ratio);
        if (_zoomScale <= 1.01) {
            _zoomScale = 1.0;
            _panOffset = CGPointZero;
        }
        [self markDisplayNeedsRedraw];
    } else {
        _multiTouchActive = NO;
        [self markDisplayNeedsRedraw];
    }
}

- (void)onCanvasTwoFingerPan:(UIPanGestureRecognizer *)gr {
    if (self.activeSource == ILXDisplaySourceNone) return;
    if (gr.state == UIGestureRecognizerStateBegan) {
        _multiTouchActive = YES;
        _twoPanLast = [gr translationInView:self];
        _scrollAccumY = 0.0;
    } else if (gr.state == UIGestureRecognizerStateChanged) {
        CGPoint cur = [gr translationInView:self];
        CGFloat dx = cur.x - _twoPanLast.x;
        CGFloat dy = cur.y - _twoPanLast.y;
        if (_zoomScale > 1.01) {
            _panOffset.x += dx;
            _panOffset.y += dy;
            _pinchStartOffset.x += dx;
            _pinchStartOffset.y += dy;
            [self markDisplayNeedsRedraw];
        } else if (_trackpadMode && self.activeSource != ILXDisplaySourceNone && [self activeFBWidth] > 0 && [self activeFBHeight] > 0) {
            /* 2-finger vertical drag at 1.0x sends scroll wheel events (button 4=8, button 5=16) */
            uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
            _scrollAccumY += dy;
            uint16_t cx = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
            uint16_t cy = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
            while (_scrollAccumY >= 24.0) {
                [self sendVNCPointerX:cx y:cy buttons:8];
                [self sendVNCPointerX:cx y:cy buttons:0];
                _scrollAccumY -= 24.0;
            }
            while (_scrollAccumY <= -24.0) {
                [self sendVNCPointerX:cx y:cy buttons:16];
                [self sendVNCPointerX:cx y:cy buttons:0];
                _scrollAccumY += 24.0;
            }
        }
        _twoPanLast = cur;
    } else {
        _multiTouchActive = NO;
    }
}

- (BOOL)mapViewPoint:(CGPoint)pt toFBX:(uint16_t *)ox fby:(uint16_t *)oy {
    uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
    if (_contentRect.size.width < 1 || _contentRect.size.height < 1 || fw == 0 || fh == 0) return NO;
    CGFloat nx = (pt.x - _contentRect.origin.x) / _contentRect.size.width;
    CGFloat ny = (pt.y - _contentRect.origin.y) / _contentRect.size.height;
    nx = MAX(0.0, MIN(1.0, nx));
    ny = MAX(0.0, MIN(1.0, ny));
    *ox = (uint16_t)(nx * (fw - 1));
    *oy = (uint16_t)(ny * (fh - 1));
    return YES;
}

- (void)moveTrackpadByDelta:(CGPoint)delta buttons:(uint8_t)buttons {
    uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
    if (fw == 0 || fh == 0) return;
    CGFloat cw = MAX(1.0, _contentRect.size.width);
    CGFloat ch = MAX(1.0, _contentRect.size.height);
    CGFloat sx = ((CGFloat)fw / cw) * 1.35;
    CGFloat sy = ((CGFloat)fh / ch) * 1.35;
    _cursorX = MAX(0.0, MIN((CGFloat)(fw - 1), _cursorX + delta.x * sx));
    _cursorY = MAX(0.0, MIN((CGFloat)(fh - 1), _cursorY + delta.y * sy));
    [self sendVNCPointerX:(uint16_t)_cursorX y:(uint16_t)_cursorY buttons:buttons];
}

- (void)onCanvasTap:(UITapGestureRecognizer *)gr {
    uint16_t x = 0, y = 0;
    uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
    if (_trackpadMode) {
        if (fw == 0 || fh == 0) return;
        x = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
        y = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
    } else {
        if (![self mapViewPoint:[gr locationInView:self] toFBX:&x fby:&y]) return;
        _cursorX = x; _cursorY = y;
    }
    [self sendVNCPointerX:x y:y buttons:1];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.04 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [self sendVNCPointerX:x y:y buttons:0];
    });
}

- (void)onCanvasRightTap:(UITapGestureRecognizer *)gr {
    uint16_t x = 0, y = 0;
    uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
    if (_trackpadMode) {
        if (fw == 0 || fh == 0) return;
        x = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
        y = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
    } else {
        if (![self mapViewPoint:[gr locationInView:self] toFBX:&x fby:&y]) return;
        _cursorX = x; _cursorY = y;
    }
    [self sendVNCPointerX:x y:y buttons:4];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.04 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [self sendVNCPointerX:x y:y buttons:0];
    });
}

- (void)onCanvasPan:(UIPanGestureRecognizer *)gr {
    if (_multiTouchActive) return;
    if (_trackpadMode) {
        CGPoint cur = [gr translationInView:self];
        if (gr.state == UIGestureRecognizerStateBegan) {
            _trackpadLastPt = cur;
        } else if (gr.state == UIGestureRecognizerStateChanged) {
            CGPoint d = CGPointMake(cur.x - _trackpadLastPt.x, cur.y - _trackpadLastPt.y);
            _trackpadLastPt = cur;
            [self moveTrackpadByDelta:d buttons:0];
        } else {
            /* Always flush final pointer position so X11 cursor stays locked to GPU cursor! */
            uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
            if (fw > 0 && fh > 0) {
                uint16_t cx = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
                uint16_t cy = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
                [self sendVNCPointerX:cx y:cy buttons:0 force:YES];
            }
        }
        return;
    }
    uint16_t x = 0, y = 0;
    if (![self mapViewPoint:[gr locationInView:self] toFBX:&x fby:&y]) return;
    _cursorX = x; _cursorY = y;
    if (gr.state == UIGestureRecognizerStateBegan || gr.state == UIGestureRecognizerStateChanged) {
        [self sendVNCPointerX:x y:y buttons:1];
    } else {
        [self sendVNCPointerX:x y:y buttons:0];
    }
}

- (void)onCanvasLongPressDrag:(UILongPressGestureRecognizer *)gr {
    uint32_t fw = [self activeFBWidth], fh = [self activeFBHeight];
    if (!_trackpadMode || _multiTouchActive || fw == 0 || fh == 0) return;
    CGPoint loc = [gr locationInView:self];
    if (gr.state == UIGestureRecognizerStateBegan) {
        _longDragLastPt = loc;
        uint16_t cx = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
        uint16_t cy = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
        [self sendVNCPointerX:cx y:cy buttons:1];
    } else if (gr.state == UIGestureRecognizerStateChanged) {
        CGPoint d = CGPointMake(loc.x - _longDragLastPt.x, loc.y - _longDragLastPt.y);
        _longDragLastPt = loc;
        [self moveTrackpadByDelta:d buttons:1];
    } else {
        uint16_t cx = (uint16_t)MAX(0, MIN((int)fw - 1, (int)_cursorX));
        uint16_t cy = (uint16_t)MAX(0, MIN((int)fh - 1, (int)_cursorY));
        [self sendVNCPointerX:cx y:cy buttons:0];
    }
}

- (void)spawnManagedXvnc:(NSString *)xvncGuest {
    NSString *rootfs = [ILXSettings shared].rootfsPath;
    NSString *helper = [ILXProcessSession bundledHelperPath];
    int rw = 1024, rh = 640;
    [self desiredDisplayWidth:&rw height:&rh];
    NSString *geom = [NSString stringWithFormat:@"%dx%d", rw, rh];

    NSArray<NSString *> *envArr = @[
        [NSString stringWithFormat:@"ILX_ROOT=%@", rootfs],
        [NSString stringWithFormat:@"ILX_LIBS=%@", [ILXProcessSession bundledGuestLibsPath]],
        [NSString stringWithFormat:@"ILX_MEM_LIMIT_MB=%ld", (long)[ILXSettings shared].memoryLimitMB],
        @"ILX_NO_SHARE_CWD=1",
        @"ILX_HOME=/root",
        @"ILX_NO_X18_PROBE=1",
        @"HOME=/root",
        @"TMPDIR=/tmp",
    ];
    const char *argv[] = {
        helper.fileSystemRepresentation,
        xvncGuest.UTF8String,
        ":0", "-rfbport", "5900", "-SecurityTypes", "None",
        "+extension", "Composite",
        "-geometry", geom.UTF8String,
        NULL
    };
    const char **envp = (const char **)calloc(envArr.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < envArr.count; i++) envp[i] = envArr[i].UTF8String;
    pid_t pid = -1;
    int rc = posix_spawn(&pid, helper.fileSystemRepresentation, NULL, NULL,
                         (char *const *)argv, (char *const *)envp);
    free(envp);
    if (rc == 0 && pid > 0) {
        _xServerPid = pid;
        self.attachedSession.protectedDisplayPid = pid;
        self.statusBadge.text = [NSString stringWithFormat:@"Starting Xvnc (%dx%d)...", rw, rh];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self onConnectVNC];
        });
    } else {
        self.statusBadge.text = @"VNC :5900 offline";
        self.overlayLabel.hidden = NO;
        self.overlayLabel.text = self.hardwareSummary;
    }
}

- (void)onStopDisplay {
    [self stopDisplayServices];
    _zoomScale = 1.0;
    _panOffset = CGPointZero;
    self.resetZoomBtn.hidden = YES;
    self.statusBadge.text = @"Stopped";
    self.overlayLabel.hidden = NO;
    self.overlayLabel.text = self.hardwareSummary;
    [self renderStatusFrame];
}

- (void)stopDisplayServices {
    [self disconnectVNC];
    [self disconnectX11Input];
    [self unmapXvfb];
    if (_xServerPid > 0) {
        pid_t xp = _xServerPid;
        _xServerPid = -1;
        self.attachedSession.protectedDisplayPid = -1;
        kill(xp, SIGTERM);
        usleep(30000);
        if (waitpid(xp, NULL, WNOHANG) == 0) {
            kill(xp, SIGKILL);
            waitpid(xp, NULL, WNOHANG);
        }
    }
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    self.activeSource = ILXDisplaySourceNone;
}

#pragma mark - Metal Aspect-Fit Rendering

- (void)renderStatusFrame {
    if (!self.device || !self.queue) return;
    id<CAMetalDrawable> drawable = [self.metalLayer nextDrawable];
    if (!drawable) return;

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = drawable.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1.0);

    id<MTLCommandBuffer> cmd = [self.queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    [enc endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
}

- (ILXBackendKind)backendKind { return ILXBackendKindMetalCanvas; }
- (NSString *)backendDisplayName { return @"Display / GPU"; }
- (UIView *)backendView { return self; }
- (void)attachSession:(ILXProcessSession *)session { self.attachedSession = session; }
- (void)detachSession { self.attachedSession = nil; }

- (void)presentRGBAFramebuffer:(const uint8_t *)pixels
                         width:(uint32_t)width
                        height:(uint32_t)height
                   bytesPerRow:(uint32_t)bytesPerRow {
    (void)[self drawRGBAFramebuffer:pixels width:width height:height bytesPerRow:bytesPerRow];
}

- (BOOL)drawRGBAFramebuffer:(const uint8_t *)pixels
                      width:(uint32_t)width
                     height:(uint32_t)height
                bytesPerRow:(uint32_t)bytesPerRow {
    if (!self.device || !self.queue || !self.pipeline || !pixels || !width || !height) return NO;
    if (self.bounds.size.width < 1.0 || self.bounds.size.height < 1.0) return NO;
    if (!(_fbZeroCopy && self.activeSource == ILXDisplaySourceXvfb && self.fbTexture &&
          self.fbTexture.width == width && self.fbTexture.height == height)) {
        if (!self.fbTexture || self.fbTexture.width != width || self.fbTexture.height != height) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:width
                                                                                         height:height
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            self.fbTexture = [self.device newTextureWithDescriptor:td];
        }
        [self.fbTexture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                          mipmapLevel:0
                            withBytes:pixels
                          bytesPerRow:bytesPerRow];
    }

    id<CAMetalDrawable> drawable = [self.metalLayer nextDrawable];
    if (!drawable) return NO;

    /* Compute aspect-preserving destination rect below the 44pt toolbar (and above keyboard) */
    CGFloat topBarH = 44.0;
    CGFloat vw = MAX(1.0, self.bounds.size.width);
    CGFloat vh = MAX(1.0, self.bounds.size.height);
    CGFloat availH = MAX(1.0, vh - topBarH - _keyboardOverlap);
    CGFloat fbAspect = (CGFloat)width / (CGFloat)height;
    CGFloat viewAspect = vw / availH;

    CGFloat baseW, baseH;
    if (fbAspect > viewAspect) {
        baseW = vw; baseH = vw / fbAspect;
    } else {
        baseH = availH; baseW = availH * fbAspect;
    }
    CGFloat z = MAX(1.0, MIN(5.0, _zoomScale));
    CGFloat dstW = baseW * z;
    CGFloat dstH = baseH * z;
    CGFloat maxPanX = MAX(0.0, (dstW - vw) * 0.5);
    CGFloat maxPanY = MAX(0.0, (dstH - availH) * 0.5);
    _panOffset.x = MAX(-maxPanX, MIN(maxPanX, _panOffset.x));
    _panOffset.y = MAX(-maxPanY, MIN(maxPanY, _panOffset.y));

    CGFloat dstX = (vw - dstW) * 0.5 + _panOffset.x;
    CGFloat dstY = topBarH + (availH - dstH) * 0.5 + _panOffset.y;
    _contentRect = CGRectMake(dstX, dstY, dstW, dstH);

    /* Convert view rect to Metal NDC [-1..1], Y-up */
    float x0 = (float)((dstX / vw) * 2.0 - 1.0);
    float x1 = (float)(((dstX + dstW) / vw) * 2.0 - 1.0);
    float yTop = (float)(1.0 - (dstY / vh) * 2.0);
    float yBot = (float)(1.0 - ((dstY + dstH) / vh) * 2.0);
    float rectNDC[4] = { x0, yBot, x1, yTop };

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = drawable.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.09, 1.0);

    /* GPU cursor overlay in Xvfb Direct mode (Xvnc draws its own cursor). */
    float cursorParams[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (self.activeSource == ILXDisplaySourceXvfb && width > 0 && height > 0) {
        cursorParams[0] = (float)(_cursorX / (double)width);
        cursorParams[1] = (float)(_cursorY / (double)height);
        cursorParams[2] = (float)width;
        cursorParams[3] = (float)height;
    }

    id<MTLCommandBuffer> cmd = [self.queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:self.pipeline];
    [enc setVertexBytes:rectNDC length:sizeof(rectNDC) atIndex:0];
    [enc setFragmentTexture:self.fbTexture atIndex:0];
    [enc setFragmentBytes:cursorParams length:sizeof(cursorParams) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    return YES;
}

@end
