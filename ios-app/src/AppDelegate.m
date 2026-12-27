#import "AppDelegate.h"
#import "ILXTerminalViewController.h"
#import "ILXSettings.h"
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>

@interface ILXNavigationController : UINavigationController
@end

@implementation ILXNavigationController
- (BOOL)shouldAutorotate { return YES; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    if (self.topViewController) return [self.topViewController supportedInterfaceOrientations];
    return UIInterfaceOrientationMaskAllButUpsideDown;
}
- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}
@end

static void ilx_silent_aq_cb(void *inUserData, AudioQueueRef inAQ, AudioQueueBufferRef inBuffer) {
    (void)inUserData;
    if (!inBuffer) return;
    memset(inBuffer->mAudioData, 0, inBuffer->mAudioDataBytesCapacity);
    inBuffer->mAudioDataByteSize = inBuffer->mAudioDataBytesCapacity;
    AudioQueueEnqueueBuffer(inAQ, inBuffer, 0, NULL);
}

@interface AppDelegate () {
    AudioQueueRef _keepAliveQueue;
    AudioQueueBufferRef _keepAliveBuffers[3];
    UIBackgroundTaskIdentifier _bgTask;
    BOOL _keepAliveRunning;
}
@end

@implementation AppDelegate

- (UIInterfaceOrientationMask)application:(UIApplication *)application supportedInterfaceOrientationsForWindow:(UIWindow *)window {
    (void)application; (void)window;
    if ([UIDevice currentDevice].userInterfaceIdiom == UIUserInterfaceIdiomPad) {
        return UIInterfaceOrientationMaskAll;
    }
    return UIInterfaceOrientationMaskAllButUpsideDown;
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    (void)application; (void)launchOptions;
    _bgTask = UIBackgroundTaskInvalid;
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    if (@available(iOS 13.0, *)) {
        self.window.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    }

    ILXTerminalViewController *vc = [[ILXTerminalViewController alloc] init];
    ILXNavigationController *nav = [[ILXNavigationController alloc] initWithRootViewController:vc];
    nav.navigationBar.barStyle = UIBarStyleBlack;
    nav.navigationBar.tintColor = [UIColor colorWithRed:0.48 green:0.64 blue:0.97 alpha:1.0];

    const ILXThemePalette *pal = [[ILXSettings shared] currentPalette];
    UIColor *barBg = [UIColor colorWithRed:((pal->barBg >> 16) & 0xFF) / 255.0
                                     green:((pal->barBg >> 8)  & 0xFF) / 255.0
                                      blue:( pal->barBg        & 0xFF) / 255.0
                                     alpha:1.0];
    if (@available(iOS 15.0, *)) {
        UINavigationBarAppearance *app = [[UINavigationBarAppearance alloc] init];
        [app configureWithOpaqueBackground];
        app.backgroundColor = barBg;
        nav.navigationBar.standardAppearance = app;
        nav.navigationBar.compactAppearance = app;
        nav.navigationBar.scrollEdgeAppearance = app;
    }

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onAudioSessionInterruption:)
                                                 name:AVAudioSessionInterruptionNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onSettingsChanged:)
                                                 name:ILXSettingsDidChangeNotification
                                               object:nil];

    self.window.rootViewController = nav;
    [self.window makeKeyAndVisible];
    return YES;
}

#pragma mark - Silent Background Keep-Alive (for sshd, Xvnc, builds)

- (void)startBackgroundKeepAlive {
    if (![ILXSettings shared].keepAliveInBackground) return;
    if (_keepAliveRunning) return;

    NSError *err = nil;
    AVAudioSession *session = [AVAudioSession sharedInstance];
    [session setCategory:AVAudioSessionCategoryPlayback
             withOptions:AVAudioSessionCategoryOptionMixWithOthers
                   error:&err];
    [session setActive:YES error:&err];

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.mSampleRate       = 8000.0;
    fmt.mFormatID         = kAudioFormatLinearPCM;
    fmt.mFormatFlags      = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mBytesPerPacket   = 2;
    fmt.mFramesPerPacket  = 1;
    fmt.mBytesPerFrame    = 2;
    fmt.mChannelsPerFrame = 1;
    fmt.mBitsPerChannel   = 16;

    OSStatus st = AudioQueueNewOutput(&fmt, ilx_silent_aq_cb, NULL, NULL, NULL, 0, &_keepAliveQueue);
    if (st != noErr || !_keepAliveQueue) return;

    /* 8000 samples/s * 2B = 16 KB/s; 16 KB buffer wakes only once per second (~0% CPU). */
    const UInt32 kBufBytes = 16384;
    for (int i = 0; i < 3; i++) {
        if (AudioQueueAllocateBuffer(_keepAliveQueue, kBufBytes, &_keepAliveBuffers[i]) == noErr &&
            _keepAliveBuffers[i]) {
            memset(_keepAliveBuffers[i]->mAudioData, 0, kBufBytes);
            _keepAliveBuffers[i]->mAudioDataByteSize = kBufBytes;
            AudioQueueEnqueueBuffer(_keepAliveQueue, _keepAliveBuffers[i], 0, NULL);
        }
    }
    AudioQueueSetParameter(_keepAliveQueue, kAudioQueueParam_Volume, 0.0f);
    if (AudioQueueStart(_keepAliveQueue, NULL) == noErr) {
        _keepAliveRunning = YES;
    } else {
        AudioQueueDispose(_keepAliveQueue, true);
        _keepAliveQueue = NULL;
    }
}

- (void)stopBackgroundKeepAlive {
    if (_keepAliveQueue) {
        AudioQueueStop(_keepAliveQueue, true);
        AudioQueueDispose(_keepAliveQueue, true);
        _keepAliveQueue = NULL;
    }
    for (int i = 0; i < 3; i++) _keepAliveBuffers[i] = NULL;
    if (_keepAliveRunning) {
        _keepAliveRunning = NO;
        [[AVAudioSession sharedInstance] setActive:NO
                                       withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                             error:nil];
    }
}

- (void)endBgTask {
    if (_bgTask != UIBackgroundTaskInvalid) {
        UIBackgroundTaskIdentifier tid = _bgTask;
        _bgTask = UIBackgroundTaskInvalid;
        [[UIApplication sharedApplication] endBackgroundTask:tid];
    }
}

- (void)applicationDidEnterBackground:(UIApplication *)application {
    if (![ILXSettings shared].keepAliveInBackground) return;
    if (_bgTask == UIBackgroundTaskInvalid) {
        __weak typeof(self) ws = self;
        _bgTask = [application beginBackgroundTaskWithName:@"com.ilinux.keepalive" expirationHandler:^{
            [ws endBgTask];
        }];
    }
    [self startBackgroundKeepAlive];
}

- (void)applicationWillEnterForeground:(UIApplication *)application {
    (void)application;
    [self stopBackgroundKeepAlive];
    [self endBgTask];
}

- (void)applicationWillTerminate:(UIApplication *)application {
    (void)application;
    [self stopBackgroundKeepAlive];
    [self endBgTask];
}

- (void)onAudioSessionInterruption:(NSNotification *)note {
    NSNumber *typeNum = note.userInfo[AVAudioSessionInterruptionTypeKey];
    if (!typeNum) return;
    AVAudioSessionInterruptionType type = (AVAudioSessionInterruptionType)typeNum.unsignedIntegerValue;
    if (type == AVAudioSessionInterruptionTypeEnded) {
        if ([UIApplication sharedApplication].applicationState == UIApplicationStateBackground &&
            [ILXSettings shared].keepAliveInBackground) {
            [self stopBackgroundKeepAlive];
            [self startBackgroundKeepAlive];
        }
    }
}

- (void)onSettingsChanged:(NSNotification *)note {
    (void)note;
    if (![ILXSettings shared].keepAliveInBackground) {
        [self stopBackgroundKeepAlive];
        [self endBgTask];
    }
}

@end
