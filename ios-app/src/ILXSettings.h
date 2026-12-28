#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

extern NSString * const ILXSettingsDidChangeNotification;

typedef NS_ENUM(NSInteger, ILXCursorStyle) {
    ILXCursorStyleBlock     = 0,
    ILXCursorStyleBar       = 1,
    ILXCursorStyleUnderline = 2,
};

typedef NS_ENUM(NSInteger, ILXGLBackend) {
    ILXGLBackendNativeGLESAndGL4ES = 0, /* Native OpenGLES.framework + GL4ES desktop GLX */
    ILXGLBackendNativeGLESOnly     = 1, /* Native OpenGLES.framework only; GLX = Software */
    ILXGLBackendZink               = 2, /* Mesa Zink (OpenGL over Vulkan) */
    ILXGLBackendSoftware           = 3, /* Mesa llvmpipe (CPU software) */
};

typedef NS_ENUM(NSInteger, ILXVulkanBackend) {
    ILXVulkanBackendMoltenVK = 0, /* Apple Metal via MoltenVK */
    ILXVulkanBackendLavapipe = 1, /* Mesa Lavapipe (CPU software) */
    ILXVulkanBackendDisabled = 2, /* Disabled */
};

typedef NS_ENUM(NSInteger, ILXDisplayResolution) {
    ILXDisplayResolutionAuto   = 0, /* Match device orientation (720x1080 / 1024x640) */
    ILXDisplayResolution720p   = 1, /* 1280x720 (Landscape) */
    ILXDisplayResolution900p   = 2, /* 1440x900 (Landscape) */
    ILXDisplayResolution1080p  = 3, /* 1920x1080 (Landscape) */
    ILXDisplayResolutionCustom = 4, /* User-specified displayWidth x displayHeight */
};

typedef struct {
    const char *name;
    uint32_t bg;
    uint32_t fg;
    uint32_t cursor;
    uint32_t selection;
    uint32_t barBg;
    uint32_t ansi[16];
} ILXThemePalette;

@interface ILXSettings : NSObject

+ (instancetype)shared;

/* Linux environment */
@property (nonatomic, copy) NSString *rootfsPath;
@property (nonatomic, copy) NSString *shellPath;
@property (nonatomic, assign) BOOL enableAMX;
@property (nonatomic, assign) ILXGLBackend glBackend;
@property (nonatomic, assign) ILXVulkanBackend vulkanBackend;
@property (nonatomic, assign) ILXDisplayResolution displayResolution;
@property (nonatomic, assign) NSInteger customDisplayWidth;
@property (nonatomic, assign) NSInteger customDisplayHeight;
@property (nonatomic, assign) BOOL enableVulkan;
@property (nonatomic, assign) BOOL enableNativeGLES;
@property (nonatomic, assign) BOOL forceZinkGL;
@property (nonatomic, assign) BOOL skipX18Probe;
@property (nonatomic, assign) BOOL verboseLog;
@property (nonatomic, assign) BOOL keepAliveInBackground;
@property (nonatomic, assign) NSInteger memoryLimitMB; /* 0 = Host RAM */
@property (nonatomic, assign) BOOL enableOomKiller;
@property (nonatomic, assign) BOOL enableNonPieDBT;

/* Terminal appearance & behavior */
@property (nonatomic, assign) NSInteger themeIndex;
@property (nonatomic, assign) CGFloat fontSize;
@property (nonatomic, assign) ILXCursorStyle cursorStyle;
@property (nonatomic, assign) BOOL cursorBlink;
@property (nonatomic, assign) NSInteger scrollbackLines;
@property (nonatomic, assign) BOOL hapticFeedback;
@property (nonatomic, assign) BOOL compactLandscapeBar;

/* Theme helpers */
+ (NSInteger)themeCount;
+ (const ILXThemePalette *)paletteAtIndex:(NSInteger)index;
- (const ILXThemePalette *)currentPalette;

/* Rootfs discovery */
+ (NSArray<NSString *> *)discoverRootfsCandidates;
+ (NSString *)defaultRootfsPath;

/* Notify listeners (call after changing settings) */
- (void)notifyChanged;

@end

NS_ASSUME_NONNULL_END
