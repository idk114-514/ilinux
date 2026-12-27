/*
 * ILXTerminalViewController.m - Interactive terminal + display switcher + Settings + Landscape.
 */
#import "ILXTerminalViewController.h"
#import "ILXProcessSession.h"
#import "ILXTerminalView.h"
#import "ILXMetalCanvasView.h"
#import "ILXSettings.h"
#import "ILXSettingsViewController.h"

@interface ILXTerminalViewController ()
@property (nonatomic, strong) ILXProcessSession *session;
@property (nonatomic, strong) ILXTerminalView *terminalView;
@property (nonatomic, strong) ILXMetalCanvasView *metalView;
@property (nonatomic, strong) UISegmentedControl *modeSwitch;
@property (nonatomic, strong) NSLayoutConstraint *terminalBottomConstraint;
@end

@implementation ILXTerminalViewController

- (BOOL)shouldAutorotate { return YES; }

- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    if ([UIDevice currentDevice].userInterfaceIdiom == UIUserInterfaceIdiomPad) {
        return UIInterfaceOrientationMaskAll;
    }
    return UIInterfaceOrientationMaskAllButUpsideDown;
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (void)applyThemeChrome {
    const ILXThemePalette *pal = [[ILXSettings shared] currentPalette];
    UIColor *bg = [UIColor colorWithRed:((pal->bg >> 16) & 0xFF) / 255.0
                                  green:((pal->bg >> 8)  & 0xFF) / 255.0
                                   blue:( pal->bg        & 0xFF) / 255.0
                                  alpha:1.0];
    UIColor *barBg = [UIColor colorWithRed:((pal->barBg >> 16) & 0xFF) / 255.0
                                     green:((pal->barBg >> 8)  & 0xFF) / 255.0
                                      blue:( pal->barBg        & 0xFF) / 255.0
                                     alpha:1.0];
    UIColor *accent = [UIColor colorWithRed:((pal->cursor >> 16) & 0xFF) / 255.0
                                      green:((pal->cursor >> 8)  & 0xFF) / 255.0
                                       blue:( pal->cursor        & 0xFF) / 255.0
                                      alpha:1.0];
    self.view.backgroundColor = bg;
    self.navigationController.navigationBar.tintColor = accent;
    if (@available(iOS 15.0, *)) {
        UINavigationBarAppearance *app = [[UINavigationBarAppearance alloc] init];
        [app configureWithOpaqueBackground];
        app.backgroundColor = barBg;
        self.navigationController.navigationBar.standardAppearance = app;
        self.navigationController.navigationBar.compactAppearance = app;
        self.navigationController.navigationBar.scrollEdgeAppearance = app;
    }
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self applyThemeChrome];

    /* Navigation bar: Backend switcher (Terminal | Display / GPU) + Settings & Restart */
    self.modeSwitch = [[UISegmentedControl alloc] initWithItems:@[@"Terminal", @"Display / GPU"]];
    self.modeSwitch.selectedSegmentIndex = 0;
    [self.modeSwitch addTarget:self action:@selector(onModeChanged:) forControlEvents:UIControlEventValueChanged];
    self.navigationItem.titleView = self.modeSwitch;

    UIBarButtonItem *settingsBtn;
    if (@available(iOS 13.0, *)) {
        UIImage *gear = [UIImage systemImageNamed:@"gearshape"];
        settingsBtn = [[UIBarButtonItem alloc] initWithImage:gear style:UIBarButtonItemStylePlain target:self action:@selector(onOpenSettings)];
    } else {
        settingsBtn = [[UIBarButtonItem alloc] initWithTitle:@"Settings" style:UIBarButtonItemStylePlain target:self action:@selector(onOpenSettings)];
    }
    UIBarButtonItem *restartBtn;
    if (@available(iOS 13.0, *)) {
        UIImage *rel = [UIImage systemImageNamed:@"arrow.clockwise"];
        restartBtn = [[UIBarButtonItem alloc] initWithImage:rel style:UIBarButtonItemStylePlain target:self action:@selector(onRestartShell)];
    } else {
        restartBtn = [[UIBarButtonItem alloc] initWithTitle:@"Restart" style:UIBarButtonItemStylePlain target:self action:@selector(onRestartShell)];
    }
    self.navigationItem.leftBarButtonItem = settingsBtn;
    self.navigationItem.rightBarButtonItem = restartBtn;

    /* Terminal backend view (pinned to safeAreaLayoutGuide on left/right so landscape notch never clips!) */
    self.terminalView = [[ILXTerminalView alloc] initWithFrame:CGRectZero];
    self.terminalView.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:self.terminalView];

    /* Pluggable Metal Display backend view */
    self.metalView = [[ILXMetalCanvasView alloc] initWithFrame:CGRectZero];
    self.metalView.translatesAutoresizingMaskIntoConstraints = NO;
    self.metalView.hidden = YES;
    [self.view addSubview:self.metalView];

    self.terminalBottomConstraint = [self.terminalView.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor];
    [NSLayoutConstraint activateConstraints:@[
        [self.terminalView.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
        [self.terminalView.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
        [self.terminalView.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],
        self.terminalBottomConstraint,

        [self.metalView.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
        [self.metalView.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
        [self.metalView.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],
        [self.metalView.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
    ]];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onKeyboardChange:)
                                                 name:UIKeyboardWillChangeFrameNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onSettingsChanged:)
                                                 name:ILXSettingsDidChangeNotification
                                               object:nil];

    self.session = [[ILXProcessSession alloc] init];
    [self syncSessionFromSettings];
    [self.terminalView attachSession:self.session];
    [self.metalView attachSession:self.session];

    __weak typeof(self) ws = self;
    self.session.onOutput = ^(NSData *data) {
        [ws.terminalView feedData:data];
    };
    self.session.onExit = ^(int status) {
        if (status == 199) {
            [ws.metalView stopDisplayServices];
            [ws.session killAllGuestProcessesAndCleanTmp];
            [ws.terminalView feedUTF8String:
                @"\r\n\x1b[36m[iLinux] Rebooting — all guest processes killed, reloading shell...\x1b[0m\r\n"];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.18 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                [ws startShellSession];
            });
            return;
        }
        [ws.terminalView feedUTF8String:[NSString stringWithFormat:
            @"\r\n\x1b[33m[ilinux-ios exited with status %d — tap ↻ to start a new shell]\x1b[0m\r\n", status]];
    };
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self updateLandscapeChromeForSize:self.view.bounds.size];
    if (!self.session.isRunning) {
        [self startShellSession];
    }
    if (!self.terminalView.hidden) {
        [self.terminalView becomeFirstResponder];
    }
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [self.metalView stopDisplayServices];
    [self.session stop];
}

- (void)syncSessionFromSettings {
    ILXSettings *cfg = [ILXSettings shared];
    self.session.rootfsPath = cfg.rootfsPath;
    self.session.shellPath  = cfg.shellPath;
}

- (void)updateLandscapeChromeForSize:(CGSize)size {
    BOOL landscape = (size.width > size.height) && ([UIDevice currentDevice].userInterfaceIdiom == UIUserInterfaceIdiomPhone);
    BOOL compact = landscape && [ILXSettings shared].compactLandscapeBar;
    self.modeSwitch.apportionsSegmentWidthsByContent = compact;
    [self.navigationController setNavigationBarHidden:NO animated:NO];
}

- (void)viewWillTransitionToSize:(CGSize)size withTransitionCoordinator:(id<UIViewControllerTransitionCoordinator>)coordinator {
    [super viewWillTransitionToSize:size withTransitionCoordinator:coordinator];
    [coordinator animateAlongsideTransition:^(id<UIViewControllerTransitionCoordinatorContext> ctx) {
        (void)ctx;
        [self updateLandscapeChromeForSize:size];
        [self.view layoutIfNeeded];
    } completion:^(id<UIViewControllerTransitionCoordinatorContext> ctx) {
        (void)ctx;
        [self.terminalView setNeedsLayout];
        [self.terminalView layoutIfNeeded];
    }];
}

- (void)viewSafeAreaInsetsDidChange {
    [super viewSafeAreaInsetsDidChange];
    [self.terminalView setNeedsLayout];
}

- (void)startShellSession {
    [self syncSessionFromSettings];
    [self.view layoutIfNeeded];
    NSError *err = nil;
    [self.terminalView feedUTF8String:[NSString stringWithFormat:
        @"\x1b[36m[iLinux iOS]\x1b[0m rootfs: %@\r\n", self.session.rootfsPath]];
    if (![self.session startWithCols:self.terminalView.cols rows:self.terminalView.rows error:&err]) {
        [self.terminalView feedUTF8String:[NSString stringWithFormat:
            @"\x1b[31m[error]\x1b[0m %@\r\n", err.localizedDescription ?: @"Failed to start ilinux-ios"]];
    }
}

- (void)onModeChanged:(UISegmentedControl *)seg {
    BOOL showDisplay = (seg.selectedSegmentIndex == 1);
    self.terminalView.hidden = showDisplay;
    self.metalView.hidden = !showDisplay;
    [self.metalView setActiveDisplay:showDisplay];
    if (showDisplay) {
        [self.terminalView resignFirstResponder];
    } else {
        [self.terminalView becomeFirstResponder];
    }
}

- (void)onRestartShell {
    [self.metalView stopDisplayServices];
    [self.session killAllGuestProcessesAndCleanTmp];
    [self.terminalView clearTerminal];
    [self startShellSession];
}

- (void)onOpenSettings {
    ILXSettingsViewController *svc = [[ILXSettingsViewController alloc] init];
    __weak typeof(self) ws = self;
    svc.onRestartRequested = ^{
        [ws onRestartShell];
    };
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:svc];
    nav.modalPresentationStyle = UIModalPresentationFormSheet;
    if (@available(iOS 13.0, *)) {
        nav.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    }
    [self presentViewController:nav animated:YES completion:nil];
}

- (void)onSettingsChanged:(NSNotification *)note {
    (void)note;
    [self applyThemeChrome];
    [self.terminalView applySettings];
    [self updateLandscapeChromeForSize:self.view.bounds.size];
}

- (void)onKeyboardChange:(NSNotification *)note {
    CGRect endFrame = [note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    CGRect local = [self.view convertRect:endFrame fromView:nil];
    CGFloat overlap = MAX(0.0, CGRectGetMaxY(self.view.bounds) - local.origin.y - self.view.safeAreaInsets.bottom);
    self.terminalBottomConstraint.constant = -overlap;
    NSTimeInterval dur = [note.userInfo[UIKeyboardAnimationDurationUserInfoKey] doubleValue];
    [UIView animateWithDuration:dur animations:^{
        [self.view layoutIfNeeded];
    } completion:^(BOOL finished) {
        (void)finished;
        [self.terminalView setNeedsLayout];
    }];
}

@end
