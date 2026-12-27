#import <UIKit/UIKit.h>
#import "ILXDisplayBackend.h"

NS_ASSUME_NONNULL_BEGIN

@interface ILXTerminalView : UIView <UITextInput, ILXDisplayBackend>

@property (nonatomic, assign, readonly) int cols;
@property (nonatomic, assign, readonly) int rows;
@property (nonatomic, assign) CGFloat fontSize;
@property (nonatomic, copy, nullable) void (^onInput)(NSData *data);
@property (nonatomic, copy, nullable) void (^onResize)(int cols, int rows);

- (void)feedData:(NSData *)data;
- (void)feedUTF8String:(NSString *)str;
- (void)clearTerminal;
- (void)applySettings;
- (void)pasteFromClipboard;

@end

NS_ASSUME_NONNULL_END
