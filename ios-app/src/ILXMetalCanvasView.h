/*
 * ILXMetalCanvasView.h - Live CAMetalLayer GPU display backend for iLinux iOS.
 *
 * Supports:
 *   1. Direct zero-copy Xvfb shared-memory framebuffer (<rootfs>/tmp/Xvfb_screen0 XWD)
 *      and raw RGBA framebuffer (<rootfs>/tmp/ilx_fb0) via Metal textured quad shader
 *   2. Built-in native RFB 3.8 VNC client (127.0.0.1:5900) with touch-to-mouse input
 *   3. One-tap Xvfb / Xvnc launcher using bundled ilinux-ios + MoltenVK
 *   4. Hardware diagnostics card (Apple GPU / Metal / MoltenVK / Accelerate AMX)
 */
#import <UIKit/UIKit.h>
#import <QuartzCore/CAMetalLayer.h>
#import "ILXDisplayBackend.h"

NS_ASSUME_NONNULL_BEGIN

@interface ILXMetalCanvasView : UIView <ILXDisplayBackend>

@property (nonatomic, readonly) CAMetalLayer *metalLayer;
@property (nonatomic, readonly, copy) NSString *hardwareSummary;

- (void)renderStatusFrame;
- (void)setActiveDisplay:(BOOL)active;
- (void)stopDisplayServices;

@end

NS_ASSUME_NONNULL_END
