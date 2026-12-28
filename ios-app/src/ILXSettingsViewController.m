/*
 * ILXSettingsViewController.m - Native dark-mode Settings panel for iLinux.
 */
#import "ILXSettingsViewController.h"
#import "ILXSettings.h"
#import "ILXProcessSession.h"
#import <Metal/Metal.h>

typedef NS_ENUM(NSInteger, ILXSettingsSection) {
    ILXSecEnvironment = 0,
    ILXSecTerminal,
    ILXSecRuntimeFlags,
    ILXSecDiagnostics,
    ILXSecCount
};

@interface ILXSettingsViewController ()
@property (nonatomic, assign) BOOL needsRestart;
@property (nonatomic, copy) NSString *gpuName;
@end

@implementation ILXSettingsViewController

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    return UIInterfaceOrientationMaskAllButUpsideDown;
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Settings";
    if (@available(iOS 13.0, *)) {
        self.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    }
    self.view.backgroundColor = [UIColor colorWithRed:0.06 green:0.07 blue:0.10 alpha:1.0];
    self.tableView.backgroundColor = self.view.backgroundColor;

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    self.gpuName = dev ? dev.name : @"Unavailable (check entitlements)";

    UIBarButtonItem *doneBtn = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone
                                                                             target:self
                                                                             action:@selector(onDone)];
    self.navigationItem.rightBarButtonItem = doneBtn;
}

- (void)onDone {
    [[ILXSettings shared] notifyChanged];
    BOOL restart = self.needsRestart;
    void (^cb)(void) = self.onRestartRequested;
    [self dismissViewControllerAnimated:YES completion:^{
        if (restart && cb) cb();
    }];
}

#pragma mark - Table Data Source

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    (void)tableView;
    return ILXSecCount;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    (void)tableView;
    switch (section) {
    case ILXSecEnvironment:  return 3; /* Rootfs, Shell, Restart Shell Now */
    case ILXSecTerminal:     return 7; /* Theme, Font Size, Cursor Style, Cursor Blink, Scrollback, Haptic, Compact Landscape */
    case ILXSecRuntimeFlags: return 9; /* OpenGL, Vulkan, Resolution, Mem Limit, OOM Killer, Non-PIE DBT, Keep Alive, Skip x18, Verbose */
    case ILXSecDiagnostics:  return 4; /* GPU, MoltenVK, Guest Libs, Version */
    default: return 0;
    }
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    (void)tableView;
    switch (section) {
    case ILXSecEnvironment:  return @"Linux Environment";
    case ILXSecTerminal:     return @"Terminal Appearance & Behavior";
    case ILXSecRuntimeFlags: return @"Runtime & Acceleration";
    case ILXSecDiagnostics:  return @"Hardware & Bundle Diagnostics";
    default: return nil;
    }
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    (void)tableView;
    if (section == ILXSecEnvironment) {
        return @"Changes to Rootfs, Shell, or Runtime flags restart the shell automatically when you tap Done.";
    }
    if (section == ILXSecTerminal) {
        return @"Pinch to zoom, long-press or double-tap to select & copy, and use the iOS Chinese keyboard directly for UTF-8 IME input.";
    }
    if (section == ILXSecRuntimeFlags) {
        return @"OpenGL/GLES and Vulkan backends are independently switchable without overwriting rootfs libraries. Non-PIE DBT Compatibility translates legacy ET_EXEC (< 4 GB) binaries like Debian python3.13, gcc, uv, and claude with zero overhead on normal PIE apps. Userland OOM Killer logs to /dev/kmsg (dmesg).";
    }
    return nil;
}

- (UISwitch *)makeSwitchWithTag:(NSInteger)tag on:(BOOL)on {
    UISwitch *sw = [[UISwitch alloc] init];
    sw.on = on;
    sw.tag = tag;
    sw.onTintColor = [UIColor colorWithRed:0.48 green:0.64 blue:0.97 alpha:1.0];
    [sw addTarget:self action:@selector(onSwitchChanged:) forControlEvents:UIControlEventValueChanged];
    return sw;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"ilx_cell"];
    if (!cell) {
        cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"ilx_cell"];
    }
    cell.accessoryView = nil;
    cell.accessoryType = UITableViewCellAccessoryNone;
    cell.selectionStyle = UITableViewCellSelectionStyleDefault;
    cell.textLabel.textColor = [UIColor whiteColor];
    cell.detailTextLabel.textColor = [UIColor colorWithWhite:0.65 alpha:1.0];
    cell.detailTextLabel.text = nil;
    cell.backgroundColor = [UIColor colorWithRed:0.10 green:0.12 blue:0.17 alpha:1.0];

    ILXSettings *cfg = [ILXSettings shared];

    if (ip.section == ILXSecEnvironment) {
        if (ip.row == 0) {
            cell.textLabel.text = @"Rootfs Path";
            cell.detailTextLabel.text = cfg.rootfsPath.lastPathComponent ?: cfg.rootfsPath;
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 1) {
            cell.textLabel.text = @"Login Shell";
            cell.detailTextLabel.text = cfg.shellPath;
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else {
            cell.textLabel.text = @"Restart Shell Session";
            cell.textLabel.textColor = [UIColor colorWithRed:0.97 green:0.46 blue:0.56 alpha:1.0];
        }
    } else if (ip.section == ILXSecTerminal) {
        if (ip.row == 0) {
            cell.textLabel.text = @"Color Theme";
            cell.detailTextLabel.text = [NSString stringWithUTF8String:[cfg currentPalette]->name];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 1) {
            cell.textLabel.text = [NSString stringWithFormat:@"Font Size (%.1f pt)", cfg.fontSize];
            UIStepper *st = [[UIStepper alloc] init];
            st.minimumValue = 8.0;
            st.maximumValue = 26.0;
            st.stepValue = 0.5;
            st.value = cfg.fontSize;
            [st addTarget:self action:@selector(onFontStepper:) forControlEvents:UIControlEventValueChanged];
            cell.accessoryView = st;
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else if (ip.row == 2) {
            cell.textLabel.text = @"Cursor Style";
            NSArray *names = @[@"Block", @"Bar (I-Beam)", @"Underline"];
            NSInteger idx = MAX(0, MIN(2, (NSInteger)cfg.cursorStyle));
            cell.detailTextLabel.text = names[(NSUInteger)idx];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 3) {
            cell.textLabel.text = @"Cursor Blink";
            cell.accessoryView = [self makeSwitchWithTag:101 on:cfg.cursorBlink];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else if (ip.row == 4) {
            cell.textLabel.text = @"Scrollback Lines";
            cell.detailTextLabel.text = [NSString stringWithFormat:@"%ld", (long)cfg.scrollbackLines];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 5) {
            cell.textLabel.text = @"Haptic Feedback";
            cell.accessoryView = [self makeSwitchWithTag:102 on:cfg.hapticFeedback];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else {
            cell.textLabel.text = @"Compact Bar in Landscape";
            cell.accessoryView = [self makeSwitchWithTag:103 on:cfg.compactLandscapeBar];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        }
    } else if (ip.section == ILXSecRuntimeFlags) {
        if (ip.row == 0) {
            cell.textLabel.text = @"OpenGL / GLES Backend";
            NSArray *names = @[@"GLES + GL4ES", @"GLES Only (GLX=SW)", @"Zink (Vulkan)", @"Software (llvmpipe)"];
            NSInteger idx = MAX(0, MIN(3, (NSInteger)cfg.glBackend));
            cell.detailTextLabel.text = names[(NSUInteger)idx];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 1) {
            cell.textLabel.text = @"Vulkan Backend";
            NSArray *names = @[@"MoltenVK (Metal)", @"Lavapipe (CPU)", @"Disabled"];
            NSInteger idx = MAX(0, MIN(2, (NSInteger)cfg.vulkanBackend));
            cell.detailTextLabel.text = names[(NSUInteger)idx];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 2) {
            cell.textLabel.text = @"Display Resolution";
            if (cfg.displayResolution == ILXDisplayResolutionCustom) {
                cell.detailTextLabel.text = [NSString stringWithFormat:@"%ld×%ld", (long)cfg.customDisplayWidth, (long)cfg.customDisplayHeight];
            } else {
                NSArray *names = @[@"Auto (Screen)", @"1280×720", @"1440×900", @"1920×1080"];
                NSInteger idx = MAX(0, MIN(3, (NSInteger)cfg.displayResolution));
                cell.detailTextLabel.text = names[(NSUInteger)idx];
            }
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 3) {
            cell.textLabel.text = @"Linux Memory Limit";
            cell.detailTextLabel.text = cfg.memoryLimitMB > 0
                ? [NSString stringWithFormat:@"%ld MB", (long)cfg.memoryLimitMB]
                : @"Unlimited (Host)";
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        } else if (ip.row == 4) {
            cell.textLabel.text = @"Userland Linux OOM Killer";
            cell.accessoryView = [self makeSwitchWithTag:206 on:cfg.enableOomKiller];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else if (ip.row == 5) {
            cell.textLabel.text = @"Non-PIE DBT Compatibility";
            cell.accessoryView = [self makeSwitchWithTag:208 on:cfg.enableNonPieDBT];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else if (ip.row == 6) {
            cell.textLabel.text = @"Keep Alive in Background";
            cell.accessoryView = [self makeSwitchWithTag:204 on:cfg.keepAliveInBackground];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else if (ip.row == 7) {
            cell.textLabel.text = @"Skip x18 Startup Probe";
            cell.accessoryView = [self makeSwitchWithTag:202 on:cfg.skipX18Probe];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        } else {
            cell.textLabel.text = @"Verbose Runtime Logs";
            cell.accessoryView = [self makeSwitchWithTag:203 on:cfg.verboseLog];
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
        }
    } else if (ip.section == ILXSecDiagnostics) {
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        if (ip.row == 0) {
            cell.textLabel.text = @"Metal GPU";
            cell.detailTextLabel.text = self.gpuName;
        } else if (ip.row == 1) {
            cell.textLabel.text = @"MoltenVK.framework";
            NSString *mvk = [ILXProcessSession bundledMoltenVKPath];
            cell.detailTextLabel.text = mvk.length ? @"Bundled (Ready)" : @"Missing";
        } else if (ip.row == 2) {
            cell.textLabel.text = @"Guest Bridge Libs (/ilx/lib)";
            NSString *gl = [ILXProcessSession bundledGuestLibsPath];
            BOOL okVk = [[NSFileManager defaultManager] fileExistsAtPath:[gl stringByAppendingPathComponent:@"libilx_vk_icd.so"]];
            BOOL okGl = [[NSFileManager defaultManager] fileExistsAtPath:[gl stringByAppendingPathComponent:@"gles/libEGL.so.1"]];
            BOOL ok4  = [[NSFileManager defaultManager] fileExistsAtPath:[gl stringByAppendingPathComponent:@"gl4es/libGL.so.1"]];
            cell.detailTextLabel.text = (okVk && okGl && ok4) ? @"cblas + gpu + vk + gles + gl4es"
                                      : ((okVk && okGl) ? @"cblas + gpu + vk + gles"
                                      : (okVk ? @"cblas + gpu + vk_icd" : @"Missing"));
        } else {
            cell.textLabel.text = @"iLinux Version";
            NSString *v = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0.3.0";
            cell.detailTextLabel.text = [NSString stringWithFormat:@"v%@ (iOS arm64)", v];
        }
    }

    return cell;
}

#pragma mark - Controls & Pickers

- (void)onFontStepper:(UIStepper *)st {
    [ILXSettings shared].fontSize = (CGFloat)st.value;
    [[ILXSettings shared] notifyChanged];
    [self.tableView reloadRowsAtIndexPaths:@[[NSIndexPath indexPathForRow:1 inSection:ILXSecTerminal]]
                          withRowAnimation:UITableViewRowAnimationNone];
}

- (void)onSwitchChanged:(UISwitch *)sw {
    ILXSettings *cfg = [ILXSettings shared];
    switch (sw.tag) {
    case 101: cfg.cursorBlink = sw.on; break;
    case 102: cfg.hapticFeedback = sw.on; break;
    case 103: cfg.compactLandscapeBar = sw.on; break;
    case 201: cfg.enableVulkan = sw.on; self.needsRestart = YES; break;
    case 202: cfg.skipX18Probe = sw.on; self.needsRestart = YES; break;
    case 203: cfg.verboseLog = sw.on;   self.needsRestart = YES; break;
    case 204: cfg.keepAliveInBackground = sw.on; break;
    case 205: cfg.forceZinkGL = sw.on; self.needsRestart = YES; break;
    case 206: cfg.enableOomKiller = sw.on; break;
    case 207: cfg.enableNativeGLES = sw.on; self.needsRestart = YES; break;
    case 208: cfg.enableNonPieDBT = sw.on; self.needsRestart = YES; break;
    default: break;
    }
    [cfg notifyChanged];
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    ILXSettings *cfg = [ILXSettings shared];

    if (ip.section == ILXSecEnvironment) {
        if (ip.row == 0) {
            [self promptRootfsPicker];
        } else if (ip.row == 1) {
            [self promptShellPicker];
        } else if (ip.row == 2) {
            self.needsRestart = YES;
            [self onDone];
        }
    } else if (ip.section == ILXSecTerminal) {
        if (ip.row == 0) {
            UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Color Theme" message:nil preferredStyle:UIAlertControllerStyleActionSheet];
            for (NSInteger i = 0; i < [ILXSettings themeCount]; i++) {
                NSString *name = [NSString stringWithUTF8String:[ILXSettings paletteAtIndex:i]->name];
                if (i == cfg.themeIndex) name = [NSString stringWithFormat:@"✓ %@", name];
                [ac addAction:[UIAlertAction actionWithTitle:name style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                    (void)a;
                    cfg.themeIndex = i;
                    [cfg notifyChanged];
                    [tv reloadData];
                }]];
            }
            [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
            ac.popoverPresentationController.sourceView = tv;
            ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
            [self presentViewController:ac animated:YES completion:nil];
        } else if (ip.row == 2) {
            UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Cursor Style" message:nil preferredStyle:UIAlertControllerStyleActionSheet];
            NSArray *names = @[@"Block", @"Bar (I-Beam)", @"Underline"];
            for (NSInteger i = 0; i < 3; i++) {
                NSString *t = (i == (NSInteger)cfg.cursorStyle) ? [NSString stringWithFormat:@"✓ %@", names[(NSUInteger)i]] : names[(NSUInteger)i];
                [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                    (void)a;
                    cfg.cursorStyle = (ILXCursorStyle)i;
                    [cfg notifyChanged];
                    [tv reloadData];
                }]];
            }
            [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
            ac.popoverPresentationController.sourceView = tv;
            ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
            [self presentViewController:ac animated:YES completion:nil];
        } else if (ip.row == 4) {
            UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Scrollback Lines" message:nil preferredStyle:UIAlertControllerStyleActionSheet];
            for (NSNumber *n in @[@500, @1500, @3000, @5000]) {
                NSString *t = (n.integerValue == cfg.scrollbackLines)
                    ? [NSString stringWithFormat:@"✓ %ld lines", (long)n.integerValue]
                    : [NSString stringWithFormat:@"%ld lines", (long)n.integerValue];
                [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                    (void)a;
                    cfg.scrollbackLines = n.integerValue;
                    [cfg notifyChanged];
                    [tv reloadData];
                }]];
            }
            [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
            ac.popoverPresentationController.sourceView = tv;
            ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
            [self presentViewController:ac animated:YES completion:nil];
        }
    } else if (ip.section == ILXSecRuntimeFlags && ip.row == 0) {
        UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"OpenGL / GLES Backend"
                                                                    message:@"Choose how OpenGL ES & Desktop OpenGL apps render"
                                                             preferredStyle:UIAlertControllerStyleActionSheet];
        NSArray<NSString *> *opts = @[
            @"Native OpenGLES + GL4ES (Recommended)",
            @"Native OpenGLES Only (GLX = Software)",
            @"Zink (Desktop OpenGL over Vulkan)",
            @"Software (Mesa llvmpipe)"
        ];
        for (NSInteger i = 0; i < (NSInteger)opts.count; i++) {
            NSString *t = (i == (NSInteger)cfg.glBackend) ? [NSString stringWithFormat:@"✓ %@", opts[(NSUInteger)i]] : opts[(NSUInteger)i];
            [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                (void)a;
                cfg.glBackend = (ILXGLBackend)i;
                self.needsRestart = YES;
                [cfg notifyChanged];
                [tv reloadData];
            }]];
        }
        [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        ac.popoverPresentationController.sourceView = tv;
        ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
        [self presentViewController:ac animated:YES completion:nil];
    } else if (ip.section == ILXSecRuntimeFlags && ip.row == 1) {
        UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Vulkan Backend"
                                                                    message:@"Independent from Native OpenGLES"
                                                             preferredStyle:UIAlertControllerStyleActionSheet];
        NSArray<NSString *> *opts = @[
            @"MoltenVK (Apple Metal GPU)",
            @"Lavapipe (Mesa CPU Software)",
            @"Disabled"
        ];
        for (NSInteger i = 0; i < (NSInteger)opts.count; i++) {
            NSString *t = (i == (NSInteger)cfg.vulkanBackend) ? [NSString stringWithFormat:@"✓ %@", opts[(NSUInteger)i]] : opts[(NSUInteger)i];
            [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                (void)a;
                cfg.vulkanBackend = (ILXVulkanBackend)i;
                self.needsRestart = YES;
                [cfg notifyChanged];
                [tv reloadData];
            }]];
        }
        [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        ac.popoverPresentationController.sourceView = tv;
        ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
        [self presentViewController:ac animated:YES completion:nil];
    } else if (ip.section == ILXSecRuntimeFlags && ip.row == 2) {
        UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Display Resolution"
                                                                    message:@"Landscape presets stay landscape even in portrait mode"
                                                             preferredStyle:UIAlertControllerStyleActionSheet];
        NSArray<NSString *> *opts = @[@"Auto (Match Screen)", @"1280×720 (Landscape)", @"1440×900 (Landscape)", @"1920×1080 (Landscape)"];
        for (NSInteger i = 0; i < (NSInteger)opts.count; i++) {
            NSString *t = (i == (NSInteger)cfg.displayResolution) ? [NSString stringWithFormat:@"✓ %@", opts[(NSUInteger)i]] : opts[(NSUInteger)i];
            [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                (void)a;
                cfg.displayResolution = (ILXDisplayResolution)i;
                [cfg notifyChanged];
                [tv reloadData];
            }]];
        }
        NSString *custTitle = (cfg.displayResolution == ILXDisplayResolutionCustom)
            ? [NSString stringWithFormat:@"✓ Custom (%ld×%ld)...", (long)cfg.customDisplayWidth, (long)cfg.customDisplayHeight]
            : @"Custom (W×H)...";
        [ac addAction:[UIAlertAction actionWithTitle:custTitle style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            (void)a;
            [self promptCustomResolution];
        }]];
        [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        ac.popoverPresentationController.sourceView = tv;
        ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
        [self presentViewController:ac animated:YES completion:nil];
    } else if (ip.section == ILXSecRuntimeFlags && ip.row == 3) {
        UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Linux Memory Limit"
                                                                    message:@"Caps /proc/meminfo & triggers Userland OOM Killer above this footprint"
                                                             preferredStyle:UIAlertControllerStyleActionSheet];
        NSArray<NSNumber *> *opts = @[@1024, @1536, @2048, @2560, @3072, @4096, @0];
        for (NSNumber *n in opts) {
            NSInteger mb = n.integerValue;
            NSString *label = mb > 0 ? [NSString stringWithFormat:@"%ld MB", (long)mb] : @"Unlimited (Host RAM)";
            if (mb == cfg.memoryLimitMB) label = [NSString stringWithFormat:@"✓ %@", label];
            [ac addAction:[UIAlertAction actionWithTitle:label style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                (void)a;
                cfg.memoryLimitMB = mb;
                self.needsRestart = YES;
                [cfg notifyChanged];
                [tv reloadData];
            }]];
        }
        [ac addAction:[UIAlertAction actionWithTitle:@"Custom (MB)..." style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            (void)a;
            [self promptCustomMemoryLimit];
        }]];
        [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        ac.popoverPresentationController.sourceView = tv;
        ac.popoverPresentationController.sourceRect = [tv rectForRowAtIndexPath:ip];
        [self presentViewController:ac animated:YES completion:nil];
    }
}

- (void)promptCustomResolution {
    ILXSettings *cfg = [ILXSettings shared];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Custom Display Resolution"
                                                                message:@"Enter width x height (e.g. 1920x1080, 1280x720, 720x1280)"
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
        tf.keyboardType = UIKeyboardTypeASCIICapable;
        tf.placeholder = @"1920x1080";
        tf.text = [NSString stringWithFormat:@"%ldx%ld", (long)cfg.customDisplayWidth, (long)cfg.customDisplayHeight];
    }];
    [ac addAction:[UIAlertAction actionWithTitle:@"Apply" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        NSString *txt = [ac.textFields.firstObject.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        int w = 0, h = 0;
        if (sscanf(txt.UTF8String ?: "", "%d%*[^0-9]%d", &w, &h) == 2 && w >= 320 && h >= 240 && w <= 3840 && h <= 3840) {
            cfg.customDisplayWidth = w;
            cfg.customDisplayHeight = h;
            cfg.displayResolution = ILXDisplayResolutionCustom;
            [cfg notifyChanged];
            [self.tableView reloadData];
        }
    }]];
    [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:ac animated:YES completion:nil];
}

- (void)promptCustomMemoryLimit {
    ILXSettings *cfg = [ILXSettings shared];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Custom Linux Memory Limit"
                                                                message:@"Enter memory limit in MB (e.g. 1536, 2048, or 0 for Unlimited)"
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
        tf.keyboardType = UIKeyboardTypeNumberPad;
        tf.placeholder = @"1280";
        tf.text = [NSString stringWithFormat:@"%ld", (long)cfg.memoryLimitMB];
    }];
    [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [ac addAction:[UIAlertAction actionWithTitle:@"Save" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        NSString *s = [ac.textFields.firstObject.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (s.length > 0) {
            NSInteger val = [s integerValue];
            if (val < 0) val = 0;
            if (val > 0 && val < 256) val = 256;
            cfg.memoryLimitMB = val;
            self.needsRestart = YES;
            [cfg notifyChanged];
            [self.tableView reloadData];
        }
    }]];
    [self presentViewController:ac animated:YES completion:nil];
}

- (void)promptRootfsPicker {
    ILXSettings *cfg = [ILXSettings shared];
    NSArray<NSString *> *detected = [ILXSettings discoverRootfsCandidates];
    if (detected.count > 0) {
        UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Select Rootfs"
                                                                    message:cfg.rootfsPath
                                                             preferredStyle:UIAlertControllerStyleActionSheet];
        for (NSString *path in detected) {
            NSString *label = [path isEqualToString:cfg.rootfsPath]
                ? [NSString stringWithFormat:@"✓ %@", path]
                : path;
            [ac addAction:[UIAlertAction actionWithTitle:label style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
                (void)a;
                cfg.rootfsPath = path;
                self.needsRestart = YES;
                [self.tableView reloadData];
            }]];
        }
        [ac addAction:[UIAlertAction actionWithTitle:@"Enter Custom Path..." style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            (void)a;
            [self promptCustomRootfsPath];
        }]];
        [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        ac.popoverPresentationController.sourceView = self.tableView;
        ac.popoverPresentationController.sourceRect = [self.tableView rectForRowAtIndexPath:[NSIndexPath indexPathForRow:0 inSection:ILXSecEnvironment]];
        [self presentViewController:ac animated:YES completion:nil];
    } else {
        [self promptCustomRootfsPath];
    }
}

- (void)promptCustomRootfsPath {
    ILXSettings *cfg = [ILXSettings shared];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Custom Rootfs Path"
                                                                message:@"Full path to extracted Alpine or Debian aarch64 rootfs"
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
        tf.text = cfg.rootfsPath;
        tf.autocorrectionType = UITextAutocorrectionTypeNo;
        tf.autocapitalizationType = UITextAutocapitalizationTypeNone;
    }];
    [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [ac addAction:[UIAlertAction actionWithTitle:@"Save" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        NSString *p = [ac.textFields.firstObject.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (p.length > 0) {
            cfg.rootfsPath = p;
            self.needsRestart = YES;
            [self.tableView reloadData];
        }
    }]];
    [self presentViewController:ac animated:YES completion:nil];
}

- (void)promptShellPicker {
    ILXSettings *cfg = [ILXSettings shared];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Login Shell"
                                                                message:nil
                                                         preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSString *sh in @[@"/bin/sh", @"/bin/bash", @"/bin/ash", @"/bin/zsh"]) {
        NSString *t = [sh isEqualToString:cfg.shellPath] ? [NSString stringWithFormat:@"✓ %@", sh] : sh;
        [ac addAction:[UIAlertAction actionWithTitle:t style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            (void)a;
            cfg.shellPath = sh;
            self.needsRestart = YES;
            [self.tableView reloadData];
        }]];
    }
    [ac addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    ac.popoverPresentationController.sourceView = self.tableView;
    ac.popoverPresentationController.sourceRect = [self.tableView rectForRowAtIndexPath:[NSIndexPath indexPathForRow:1 inSection:ILXSecEnvironment]];
    [self presentViewController:ac animated:YES completion:nil];
}

@end
