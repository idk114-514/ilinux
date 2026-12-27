#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface ILXSettingsViewController : UITableViewController

@property (nonatomic, copy, nullable) void (^onRestartRequested)(void);

@end

NS_ASSUME_NONNULL_END
