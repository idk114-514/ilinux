/*
 * ILXDisplayBackend.h - Pluggable GUI display/output backend protocol for iLinux iOS.
 *
 * Designed so the initial Terminal frontend can cleanly coexist with future
 * graphical backends:
 *   - ILXBackendKindTerminal:    Native VT100/xterm-256color PTY terminal (implemented)
 *   - ILXBackendKindMetalCanvas: Direct CAMetalLayer surface for X11/Xvfb/VNC
 *                                framebuffer blits or MoltenVK VK_EXT_metal_surface
 *   - ILXBackendKindVNC / X11:   Drop-in future protocol conformers
 */
#import <UIKit/UIKit.h>

@class ILXProcessSession;

typedef NS_ENUM(NSInteger, ILXBackendKind) {
    ILXBackendKindTerminal = 0,
    ILXBackendKindMetalCanvas = 1,
    ILXBackendKindX11 = 2,
    ILXBackendKindVNC = 3,
};

@protocol ILXDisplayBackend <NSObject>
@property (nonatomic, readonly) ILXBackendKind backendKind;
@property (nonatomic, readonly) NSString *backendDisplayName;
@property (nonatomic, readonly) UIView *backendView;

- (void)attachSession:(ILXProcessSession *)session;
- (void)detachSession;
@optional
- (void)presentRGBAFramebuffer:(const uint8_t *)pixels
                         width:(uint32_t)width
                        height:(uint32_t)height
                   bytesPerRow:(uint32_t)bytesPerRow;
@end
