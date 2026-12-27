/*
 * ILXProcessSession.h - PTY + posix_spawn lifecycle manager for `ilinux-ios`.
 */
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface ILXProcessSession : NSObject

@property (nonatomic, copy) NSString *rootfsPath;
@property (nonatomic, copy) NSString *shellPath;
@property (nonatomic, readonly) pid_t childPid;
@property (nonatomic, assign) pid_t protectedDisplayPid;
@property (nonatomic, readonly, getter=isRunning) BOOL running;

@property (nonatomic, copy, nullable) void (^onOutput)(NSData *data);
@property (nonatomic, copy, nullable) void (^onExit)(int exitStatus);

+ (NSString *)defaultRootfsPath;
+ (NSString *)bundledHelperPath;
+ (NSString *)bundledGuestLibsPath;
+ (nullable NSString *)bundledMoltenVKPath;

- (BOOL)startWithCols:(int)cols rows:(int)rows error:(NSError **)error;
- (void)writeData:(NSData *)data;
- (void)writeUTF8String:(NSString *)str;
- (void)resizeCols:(int)cols rows:(int)rows;
- (void)sendSignal:(int)sig;
- (void)stop;
- (void)killAllGuestProcessesAndCleanTmp;

@end

NS_ASSUME_NONNULL_END
