/*
 * ILXTerminalView.m - High-polish native VT100 / xterm-256color terminal.
 *
 * Features:
 *   - CoreText exact-position glyph rendering (0px cursor/zoom drift at any font size)
 *   - Wide CJK / Fullwidth / Emoji wcwidth(2) grid layout + fallback font cascade
 *   - Full UITextInput IME support for Chinese (Pinyin/Wubi/Handwriting) & UTF-8 input
 *   - Sub-pixel inertial scrolling via CADisplayLink + scroll indicator + alt-screen wheel
 *   - Long-press word/range text selection with draggable handles + Copy / Select All / Paste
 *   - Configurable themes, cursor styles (Block/Bar/Underline), blink, and bracketed paste
 */
#import "ILXTerminalView.h"
#import "ILXProcessSession.h"
#import "ILXSettings.h"
#import <CoreText/CoreText.h>
#import <QuartzCore/QuartzCore.h>
#import <math.h>

#define ILX_ATTR_BOLD      (1 << 0)
#define ILX_ATTR_UNDERLINE (1 << 1)
#define ILX_ATTR_INVERSE   (1 << 2)
#define ILX_ATTR_WIDE      (1 << 3) /* leading cell of a 2-column CJK/Emoji glyph */
#define ILX_ATTR_WIDE_CONT (1 << 4) /* trailing spacer cell of a 2-column glyph */
#define ILX_ATTR_DIM       (1 << 5)

#define ILX_COLOR_DEFAULT_FG 0x00000001U
#define ILX_COLOR_DEFAULT_BG 0x00000002U

typedef struct {
    uint32_t ch;
    uint32_t fg;    /* ARGB or ILX_COLOR_DEFAULT_FG */
    uint32_t bg;    /* ARGB or ILX_COLOR_DEFAULT_BG */
    uint8_t  attrs;
} ILXCell;

typedef struct {
    int line; /* logical line index: 0..(_sbCount + _rows - 1) */
    int col;  /* 0..(_cols - 1) */
} ILXGridPos;

typedef NS_ENUM(NSInteger, ILXParseState) {
    ILXStateNormal = 0,
    ILXStateEsc,
    ILXStateCSI,
    ILXStateOSC,
    ILXStateOSCEsc,
    ILXStateCharset,
};

typedef NS_ENUM(NSInteger, ILXDragHandle) {
    ILXDragHandleNone = 0,
    ILXDragHandleStart,
    ILXDragHandleEnd,
};

/* Minimal UITextPosition / UITextRange for native iOS IME (Chinese/Japanese/Korean) */
@interface ILXTextPosition : UITextPosition
@property (nonatomic, assign) NSInteger offset;
+ (instancetype)positionWithOffset:(NSInteger)offset;
@end

@implementation ILXTextPosition
+ (instancetype)positionWithOffset:(NSInteger)offset {
    ILXTextPosition *p = [[ILXTextPosition alloc] init];
    p.offset = offset;
    return p;
}
@end

@interface ILXTextRange : UITextRange
@property (nonatomic, strong) ILXTextPosition *startPos;
@property (nonatomic, strong) ILXTextPosition *endPos;
+ (instancetype)rangeWithStart:(NSInteger)start end:(NSInteger)end;
@end

@implementation ILXTextRange
+ (instancetype)rangeWithStart:(NSInteger)start end:(NSInteger)end {
    ILXTextRange *r = [[ILXTextRange alloc] init];
    r.startPos = [ILXTextPosition positionWithOffset:start];
    r.endPos   = [ILXTextPosition positionWithOffset:end];
    return r;
}
- (UITextPosition *)start { return self.startPos; }
- (UITextPosition *)end   { return self.endPos; }
- (BOOL)isEmpty           { return self.startPos.offset == self.endPos.offset; }
@end

/* Accurate East-Asian / Emoji wcwidth(cp) -> 0, 1, or 2 columns. */
static int ilx_wcwidth(uint32_t cp) {
    if (cp == 0) return 0;
    /* Combining diacritical / zero-width marks */
    if ((cp >= 0x0300 && cp <= 0x036F) ||
        (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) ||
        (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xFE20 && cp <= 0xFE2F) ||
        cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) {
        return 0;
    }
    /* CJK, Hangul, Kana, Fullwidth forms, and Emoji blocks */
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        cp == 0x2329 || cp == 0x232A ||
        (cp >= 0x2E80 && cp <= 0x303E) ||
        (cp >= 0x3040 && cp <= 0xA4CF) ||
        (cp >= 0xA960 && cp <= 0xA97F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

static uint32_t ilx_ansi_color(int idx, const ILXThemePalette *pal) {
    if (idx < 0) return ILX_COLOR_DEFAULT_FG;
    if (idx < 16) return pal->ansi[idx];
    if (idx < 232) {
        int v = idx - 16;
        int r = (v / 36) % 6, g = (v / 6) % 6, b = v % 6;
        uint32_t R = r ? (uint32_t)(55 + r * 40) : 0;
        uint32_t G = g ? (uint32_t)(55 + g * 40) : 0;
        uint32_t B = b ? (uint32_t)(55 + b * 40) : 0;
        return 0xFF000000U | (R << 16) | (G << 8) | B;
    }
    uint32_t gray = (uint32_t)(8 + (idx - 232) * 10);
    return 0xFF000000U | (gray << 16) | (gray << 8) | gray;
}

static inline UIColor *ilx_uicolor(uint32_t argb) {
    return [UIColor colorWithRed:((argb >> 16) & 0xFF) / 255.0
                           green:((argb >> 8)  & 0xFF) / 255.0
                            blue:( argb        & 0xFF) / 255.0
                           alpha:1.0];
}

static inline UIColor *ilx_uicolor_alpha(uint32_t argb, CGFloat alpha) {
    return [UIColor colorWithRed:((argb >> 16) & 0xFF) / 255.0
                           green:((argb >> 8)  & 0xFF) / 255.0
                            blue:( argb        & 0xFF) / 255.0
                           alpha:alpha];
}

static inline int ilx_pos_cmp(ILXGridPos a, ILXGridPos b) {
    if (a.line != b.line) return a.line < b.line ? -1 : 1;
    if (a.col  != b.col)  return a.col  < b.col  ? -1 : 1;
    return 0;
}

@interface ILXTerminalView () <UIGestureRecognizerDelegate> {
    ILXCell *_grid;
    ILXCell *_altGrid;
    ILXCell *_scrollback;
    int      _sbMax;
    int      _sbCols;
    int      _sbHead;
    int      _sbCount;

    /* Smooth sub-pixel scroll position in lines (0.0 = live bottom, _sbCount = oldest top) */
    CGFloat  _scrollPos;
    CGFloat  _scrollVelocity; /* lines per second */
    CFTimeInterval _lastScrollTick;
    CGFloat  _scrollBarAlpha;
    CGFloat  _altWheelAccum;

    int      _cols;
    int      _rows;
    int      _curX, _curY;
    int      _savedX, _savedY;
    int      _altCurX, _altCurY;
    int      _scrollTop, _scrollBot;
    BOOL     _useAlt;
    BOOL     _cursorVisible;
    BOOL     _bracketedPaste;
    BOOL     _appCursorKeys;  /* DECCKM (?1h / ?1l): arrows send ESC O A..D vs ESC [ A..D */
    BOOL     _autoWrap;       /* DECAWM (?7h / ?7l): default YES */
    BOOL     _insertMode;     /* IRM (4h / 4l): insert characters instead of overwrite */
    BOOL     _wrapNext;

    /* VT100 G0/G1 charset state (0 = US ASCII 'B', 1 = DEC Special Graphics '0') */
    int      _charsetG0;
    int      _charsetG1;
    int      _activeGL;       /* 0 = G0 (SI), 1 = G1 (SO) */
    int      _charsetTarget;  /* 0 = G0 '(', 1 = G1 ')' */
    uint32_t _lastGraphicCp;  /* for CSI b (REP - repeat preceding character) */

    /* Cursor blink state */
    BOOL     _cursorBlinkOn;
    CFTimeInterval _lastActivityTime;

    uint32_t _curFg;
    uint32_t _curBg;
    int8_t   _curFgAnsi;      /* 0..7 when standard 30..37 selected, else -1 */
    uint8_t  _curAttrs;

    /* Saved cursor state (DECSC/DECRC) */
    uint32_t _savedFg, _savedBg;
    int8_t   _savedFgAnsi;
    uint8_t  _savedAttrs;
    int      _savedG0, _savedG1, _savedGL;
    BOOL     _savedWrapNext;

    ILXParseState _state;
    int      _csiParams[16];
    int      _csiCount;
    int      _csiCur;
    BOOL     _csiHasVal;
    BOOL     _csiPrivate;

    uint32_t _utf8Code;
    int      _utf8Left;

    /* Exact CoreText metrics (no ceil drift on cellW!) */
    CGFloat  _cellW;
    CGFloat  _cellH;
    CGFloat  _ascent;
    CGFloat  _descent;
    CGFloat  _padX;
    CGFloat  _padY;
    UIFont  *_font;
    UIFont  *_boldFont;
    CTFontRef _ctFont;
    CTFontRef _ctBoldFont;

    /* Selection state */
    BOOL          _hasSelection;
    ILXGridPos    _selAnchor;
    ILXGridPos    _selStart;
    ILXGridPos    _selEnd;
    ILXDragHandle _activeHandle;
    BOOL          _selDraggingLongPress;
    CGPoint       _selTouchPt;
    CGFloat       _selAutoScrollRate; /* lines/sec (+ = scroll up into history, - = scroll down) */
    CFTimeInterval _lastSelAutoTick;

    /* Pinch zoom anchor */
    CGFloat _pinchStartFontSize;

    /* UITextInput IME marked text buffer (for Chinese Pinyin / Wubi / Handwriting) */
    NSMutableString *_markedText;
    NSRange          _markedSelectedRange;
}
@property (nonatomic, weak, nullable) ILXProcessSession *session;
@property (nonatomic, assign) BOOL ctrlArmed;
@property (nonatomic, strong) UIButton *ctrlBtn;
@property (nonatomic, strong) UIScrollView *accessoryToolbar;
@property (nonatomic, strong, nullable) CADisplayLink *scrollLink;
@property (nonatomic, strong, nullable) CADisplayLink *selScrollLink;
@property (nonatomic, strong, nullable) NSTimer *blinkTimer;
@property (nonatomic, strong) UIView *selectionMenuBar;
@property (nonatomic, strong) UIImpactFeedbackGenerator *hapticGen;
@property (nonatomic, strong) UITextInputStringTokenizer *ilxTokenizer;
@end

@implementation ILXTerminalView

@synthesize inputDelegate = _inputDelegate;
@synthesize markedTextStyle = _markedTextStyle;

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        ILXSettings *cfg = [ILXSettings shared];
        const ILXThemePalette *pal = [cfg currentPalette];
        self.backgroundColor = ilx_uicolor(pal->bg);
        self.opaque = YES;
        self.contentMode = UIViewContentModeRedraw;
        self.clipsToBounds = YES;

        _padX = 6.0;
        _padY = 4.0;
        _fontSize = cfg.fontSize;
        _sbMax = (int)cfg.scrollbackLines;
        _curFg = ILX_COLOR_DEFAULT_FG;
        _curBg = ILX_COLOR_DEFAULT_BG;
        _curFgAnsi = -1;
        _savedFg = ILX_COLOR_DEFAULT_FG;
        _savedBg = ILX_COLOR_DEFAULT_BG;
        _savedFgAnsi = -1;
        _autoWrap = YES;
        _lastGraphicCp = ' ';
        _cursorVisible = YES;
        _cursorBlinkOn = YES;
        _lastActivityTime = CACurrentMediaTime();
        _markedText = [NSMutableString string];
        _markedSelectedRange = NSMakeRange(0, 0);
        _ilxTokenizer = [[UITextInputStringTokenizer alloc] initWithTextInput:self];
        _hapticGen = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];

        [self updateFontMetrics];
        [self allocGridCols:80 rows:24];
        [self buildAccessoryToolbar];
        [self buildSelectionMenuBar];

        UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(handleTap:)];
        tap.delegate = self;
        [self addGestureRecognizer:tap];

        UITapGestureRecognizer *doubleTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(handleDoubleTap:)];
        doubleTap.numberOfTapsRequired = 2;
        doubleTap.delegate = self;
        [self addGestureRecognizer:doubleTap];
        [tap requireGestureRecognizerToFail:doubleTap];

        UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)];
        pan.maximumNumberOfTouches = 1;
        pan.delegate = self;
        [self addGestureRecognizer:pan];

        UIPinchGestureRecognizer *pinch = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(handlePinch:)];
        pinch.delegate = self;
        [self addGestureRecognizer:pinch];

        UILongPressGestureRecognizer *lp = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(handleLongPress:)];
        lp.minimumPressDuration = 0.32;
        lp.delegate = self;
        [self addGestureRecognizer:lp];

        [self startBlinkTimer];
    }
    return self;
}

- (void)dealloc {
    [self stopMomentum];
    [self stopSelectionAutoScroll];
    [self.blinkTimer invalidate];
    if (_ctFont) CFRelease(_ctFont);
    if (_ctBoldFont) CFRelease(_ctBoldFont);
    free(_grid);
    free(_altGrid);
    free(_scrollback);
}

#pragma mark - ILXDisplayBackend

- (ILXBackendKind)backendKind { return ILXBackendKindTerminal; }
- (NSString *)backendDisplayName { return @"Terminal"; }
- (UIView *)backendView { return self; }

- (void)attachSession:(ILXProcessSession *)session {
    self.session = session;
    __weak typeof(self) ws = self;
    self.onInput = ^(NSData *data) { [ws.session writeData:data]; };
    self.onResize = ^(int c, int r) { [ws.session resizeCols:c rows:r]; };
}

- (void)detachSession {
    self.session = nil;
}

#pragma mark - Settings & Theme

- (void)applySettings {
    ILXSettings *cfg = [ILXSettings shared];
    const ILXThemePalette *pal = [cfg currentPalette];
    self.backgroundColor = ilx_uicolor(pal->bg);
    self.accessoryToolbar.backgroundColor = ilx_uicolor(pal->barBg);

    if ((int)cfg.scrollbackLines != _sbMax) {
        [self resizeScrollbackMax:(int)cfg.scrollbackLines cols:_cols];
    }
    if (fabs(cfg.fontSize - _fontSize) > 0.15) {
        _fontSize = cfg.fontSize;
        [self updateFontMetrics];
        [self recomputeSizeIfNeeded];
    }
    _cursorBlinkOn = YES;
    [self setNeedsDisplay];
}

- (void)startBlinkTimer {
    [self.blinkTimer invalidate];
    __weak typeof(self) ws = self;
    self.blinkTimer = [NSTimer scheduledTimerWithTimeInterval:0.55 repeats:YES block:^(NSTimer *t) {
        (void)t;
        __strong typeof(ws) s = ws;
        if (!s) return;
        if (![ILXSettings shared].cursorBlink) {
            if (!s->_cursorBlinkOn) { s->_cursorBlinkOn = YES; [s setNeedsDisplay]; }
            return;
        }
        CFTimeInterval now = CACurrentMediaTime();
        if (now - s->_lastActivityTime < 0.45) {
            if (!s->_cursorBlinkOn) { s->_cursorBlinkOn = YES; [s setNeedsDisplay]; }
            return;
        }
        s->_cursorBlinkOn = !s->_cursorBlinkOn;
        [s setNeedsDisplay];
    }];
}

#pragma mark - Font & Grid Layout (Exact CoreText Metrics -> Zero Drift)

- (void)updateFontMetrics {
    _font = [UIFont fontWithName:@"Menlo-Regular" size:_fontSize]
            ?: [UIFont monospacedSystemFontOfSize:_fontSize weight:UIFontWeightRegular];
    _boldFont = [UIFont fontWithName:@"Menlo-Bold" size:_fontSize]
                ?: [UIFont monospacedSystemFontOfSize:_fontSize weight:UIFontWeightBold];

    if (_ctFont) CFRelease(_ctFont);
    if (_ctBoldFont) CFRelease(_ctBoldFont);
    _ctFont     = CTFontCreateWithName((__bridge CFStringRef)_font.fontName, _fontSize, NULL);
    _ctBoldFont = CTFontCreateWithName((__bridge CFStringRef)_boldFont.fontName, _fontSize, NULL);

    /* Measure exact glyph advance for 'M' without ceil() so column X*cellW matches glyphs to 0.00px! */
    UniChar sample = 'M';
    CGGlyph g = 0;
    CGSize adv = CGSizeZero;
    if (_ctFont && CTFontGetGlyphsForCharacters(_ctFont, &sample, &g, 1)) {
        CTFontGetAdvancesForGlyphs(_ctFont, kCTFontOrientationHorizontal, &g, &adv, 1);
    }
    if (adv.width < 3.0) {
        adv = [@"M" sizeWithAttributes:@{ NSFontAttributeName: _font }];
    }
    _cellW = adv.width;
    _ascent  = CTFontGetAscent(_ctFont);
    _descent = CTFontGetDescent(_ctFont);
    CGFloat leading = CTFontGetLeading(_ctFont);
    _cellH = ceil(_ascent + _descent + leading) + 1.5;
    if (_cellW < 4.0) _cellW = 7.0;
    if (_cellH < 9.0) _cellH = 15.0;
}

- (void)setFontSize:(CGFloat)fontSize {
    CGFloat clamped = MAX(8.0, MIN(26.0, fontSize));
    if (fabs(clamped - _fontSize) < 0.15) return;
    _fontSize = clamped;
    [self updateFontMetrics];
    [self recomputeSizeIfNeeded];
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

- (ILXCell)blankCell {
    ILXCell c = { ' ', _curFg, _curBg, 0 };
    return c;
}

- (void)clearRow:(ILXCell *)grid row:(int)r cols:(int)c {
    ILXCell b = [self blankCell];
    ILXCell *p = grid + r * c;
    for (int x = 0; x < c; x++) p[x] = b;
}

- (void)resizeScrollbackMax:(int)newMax cols:(int)newCols {
    if (newMax < 200) newMax = 200;
    ILXCell *nsb = (ILXCell *)calloc((size_t)(newMax * newCols), sizeof(ILXCell));
    ILXCell blank = { ' ', ILX_COLOR_DEFAULT_FG, ILX_COLOR_DEFAULT_BG, 0 };
    for (int i = 0; i < newMax * newCols; i++) nsb[i] = blank;

    int newCount = 0;
    if (_scrollback && _sbCount > 0 && _sbCols > 0) {
        int keep = MIN(_sbCount, newMax);
        int startOff = _sbCount - keep;
        int copyC = MIN(_sbCols, newCols);
        for (int i = 0; i < keep; i++) {
            int oldIdx = (_sbHead - _sbCount + startOff + i + _sbMax * 2) % _sbMax;
            memcpy(nsb + i * newCols, _scrollback + oldIdx * _sbCols, (size_t)copyC * sizeof(ILXCell));
        }
        newCount = keep;
    }
    free(_scrollback);
    _scrollback = nsb;
    _sbMax = newMax;
    _sbCols = newCols;
    _sbHead = newCount % _sbMax;
    _sbCount = newCount;
    if (_scrollPos > _sbCount) _scrollPos = (CGFloat)_sbCount;
}

- (void)allocGridCols:(int)newCols rows:(int)newRows {
    if (newCols < 20) newCols = 20;
    if (newRows < 5)  newRows = 5;
    ILXCell *ng = (ILXCell *)calloc((size_t)(newCols * newRows), sizeof(ILXCell));
    ILXCell *na = (ILXCell *)calloc((size_t)(newCols * newRows), sizeof(ILXCell));
    ILXCell blank = { ' ', ILX_COLOR_DEFAULT_FG, ILX_COLOR_DEFAULT_BG, 0 };
    for (int i = 0; i < newCols * newRows; i++) { ng[i] = blank; na[i] = blank; }

    if (_grid) {
        /* If shrinking vertically while cursor is near bottom, push excess top rows into scrollback
           so the prompt stays visible instead of getting clipped off! */
        int oldStartRow = 0;
        if (!_useAlt && newRows < _rows && _curY >= newRows) {
            int drop = _curY - (newRows - 1);
            for (int y = 0; y < drop; y++) [self pushScrollbackRow:_grid + y * _cols];
            oldStartRow = drop;
            _curY -= drop;
        }
        int availOld = _rows - oldStartRow;
        int copyR = MIN(availOld, newRows);
        int copyC = MIN(_cols, newCols);
        for (int y = 0; y < copyR; y++) {
            memcpy(ng + y * newCols, _grid + (oldStartRow + y) * _cols, (size_t)copyC * sizeof(ILXCell));
            memcpy(na + y * newCols, _altGrid + y * _cols, (size_t)copyC * sizeof(ILXCell));
        }
        free(_grid);
        free(_altGrid);
    }
    _grid = ng;
    _altGrid = na;
    _cols = newCols;
    _rows = newRows;
    _scrollTop = 0;
    _scrollBot = _rows - 1;
    if (_curX >= _cols) _curX = _cols - 1;
    if (_curY >= _rows) _curY = _rows - 1;
    if (_curX < 0) _curX = 0;
    if (_curY < 0) _curY = 0;

    if (!_scrollback || _sbCols != newCols) {
        [self resizeScrollbackMax:_sbMax cols:newCols];
    }
    [self clearSelection];
}

- (void)recomputeSizeIfNeeded {
    CGRect b = self.bounds;
    if (b.size.width < 40 || b.size.height < 40) return;
    int nc = (int)floor((b.size.width  - _padX * 2.0) / _cellW);
    int nr = (int)floor((b.size.height - _padY * 2.0) / _cellH);
    if (nc < 20) nc = 20;
    if (nr < 5)  nr = 5;
    if (nc != _cols || nr != _rows) {
        [self allocGridCols:nc rows:nr];
        if (self.onResize) self.onResize(_cols, _rows);
    }
}

- (void)layoutSubviews {
    [super layoutSubviews];
    [self recomputeSizeIfNeeded];
    CGRect af = self.accessoryToolbar.frame;
    if (fabs(af.size.width - self.bounds.size.width) > 1.0 && self.bounds.size.width > 0) {
        af.size.width = self.bounds.size.width;
        self.accessoryToolbar.frame = af;
    }
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

- (void)resetTerminalState {
    _curFg = ILX_COLOR_DEFAULT_FG;
    _curBg = ILX_COLOR_DEFAULT_BG;
    _curFgAnsi = -1;
    _curAttrs = 0;
    _appCursorKeys = NO;
    _autoWrap = YES;
    _insertMode = NO;
    _bracketedPaste = NO;
    _cursorVisible = YES;
    _charsetG0 = 0;
    _charsetG1 = 0;
    _activeGL = 0;
    _wrapNext = NO;
    _lastGraphicCp = ' ';
    _scrollTop = 0;
    _scrollBot = _rows - 1;
    _useAlt = NO;
    _state = ILXStateNormal;
    _utf8Left = 0;
}

- (void)clearTerminal {
    [self resetTerminalState];
    for (int y = 0; y < _rows; y++) {
        [self clearRow:_grid row:y cols:_cols];
        [self clearRow:_altGrid row:y cols:_cols];
    }
    _curX = 0; _curY = 0; _scrollPos = 0.0;
    [self clearSelection];
    [self setNeedsDisplay];
}

#pragma mark - Scroll & VT100 / xterm-256color Engine

- (void)pushScrollbackRow:(const ILXCell *)row {
    if (_useAlt || !_scrollback || _sbMax <= 0) return;
    int copyC = MIN(_cols, _sbCols);
    ILXCell *dst = _scrollback + _sbHead * _sbCols;
    memcpy(dst, row, (size_t)copyC * sizeof(ILXCell));
    if (copyC < _sbCols) {
        ILXCell blank = { ' ', ILX_COLOR_DEFAULT_FG, ILX_COLOR_DEFAULT_BG, 0 };
        for (int x = copyC; x < _sbCols; x++) dst[x] = blank;
    }
    _sbHead = (_sbHead + 1) % _sbMax;
    if (_sbCount < _sbMax) _sbCount++;
}

- (void)scrollUpLines:(int)n {
    ILXCell *g = _useAlt ? _altGrid : _grid;
    int top = _scrollTop, bot = _scrollBot;
    if (n <= 0) n = 1;
    if (n > bot - top + 1) n = bot - top + 1;
    for (int i = 0; i < n; i++) {
        if (top == 0 && bot == _rows - 1) [self pushScrollbackRow:g + i * _cols];
    }
    int moveRows = (bot - top + 1) - n;
    if (moveRows > 0) {
        memmove(g + top * _cols, g + (top + n) * _cols, (size_t)(moveRows * _cols) * sizeof(ILXCell));
    }
    for (int y = bot - n + 1; y <= bot; y++) [self clearRow:g row:y cols:_cols];
}

- (void)scrollDownLines:(int)n {
    ILXCell *g = _useAlt ? _altGrid : _grid;
    int top = _scrollTop, bot = _scrollBot;
    if (n <= 0) n = 1;
    if (n > bot - top + 1) n = bot - top + 1;
    int moveRows = (bot - top + 1) - n;
    if (moveRows > 0) {
        memmove(g + (top + n) * _cols, g + top * _cols, (size_t)(moveRows * _cols) * sizeof(ILXCell));
    }
    for (int y = top; y < top + n; y++) [self clearRow:g row:y cols:_cols];
}

- (void)clearOverwrittenWideAtRow:(ILXCell *)row col:(int)x {
    if (x < 0 || x >= _cols) return;
    if ((row[x].attrs & ILX_ATTR_WIDE_CONT) && x > 0) {
        row[x - 1].ch = ' ';
        row[x - 1].attrs &= ~(ILX_ATTR_WIDE | ILX_ATTR_WIDE_CONT);
    } else if ((row[x].attrs & ILX_ATTR_WIDE) && x + 1 < _cols) {
        row[x + 1].ch = ' ';
        row[x + 1].attrs &= ~(ILX_ATTR_WIDE | ILX_ATTR_WIDE_CONT);
    }
}

static uint32_t ilx_dec_special_graphics(uint8_t b) {
    switch (b) {
    case '`': return 0x25C6; /* ◆ */
    case 'a': return 0x2592; /* ▒ */
    case 'f': return 0x00B0; /* ° */
    case 'g': return 0x00B1; /* ± */
    case 'j': return 0x2518; /* ┘ */
    case 'k': return 0x2510; /* ┐ */
    case 'l': return 0x250C; /* ┌ */
    case 'm': return 0x2514; /* └ */
    case 'n': return 0x253C; /* ┼ */
    case 'o': return 0x23BA; /* ⎺ */
    case 'p': return 0x23BB; /* ⎻ */
    case 'q': return 0x2500; /* ─ */
    case 'r': return 0x23BC; /* ⎼ */
    case 's': return 0x23BD; /* ⎽ */
    case 't': return 0x251C; /* ├ */
    case 'u': return 0x2524; /* ┤ */
    case 'v': return 0x2534; /* ┴ */
    case 'w': return 0x252C; /* ┬ */
    case 'x': return 0x2502; /* │ */
    case 'y': return 0x2264; /* ≤ */
    case 'z': return 0x2265; /* ≥ */
    case '{': return 0x03C0; /* π */
    case '|': return 0x2260; /* ≠ */
    case '}': return 0x00A3; /* £ */
    case '~': return 0x00B7; /* · */
    default:  return (uint32_t)b;
    }
}

- (void)putCodepoint:(uint32_t)cp {
    int w = ilx_wcwidth(cp);
    if (w == 0) return; /* ignore zero-width combining marks for clean cell alignment */
    _lastGraphicCp = cp;

    ILXCell *g = _useAlt ? _altGrid : _grid;
    if (_wrapNext || (w == 2 && _curX == _cols - 1)) {
        if (_autoWrap) {
            if (w == 2 && _curX == _cols - 1 && !_wrapNext) {
                ILXCell *row = g + _curY * _cols;
                [self clearOverwrittenWideAtRow:row col:_curX];
                row[_curX] = [self blankCell];
            }
            _curX = 0;
            if (_curY == _scrollBot) [self scrollUpLines:1];
            else if (_curY < _rows - 1) _curY++;
        } else {
            _curX = _cols - 1;
        }
        _wrapNext = NO;
    }

    ILXCell *row = g + _curY * _cols;
    if (_insertMode && _curX + w < _cols) {
        memmove(row + _curX + w, row + _curX, (size_t)(_cols - _curX - w) * sizeof(ILXCell));
    }
    [self clearOverwrittenWideAtRow:row col:_curX];
    if (w == 2 && _curX + 1 < _cols) {
        [self clearOverwrittenWideAtRow:row col:_curX + 1];
    }

    ILXCell *cell = &row[_curX];
    cell->ch = cp;
    cell->fg = _curFg;
    cell->bg = _curBg;
    cell->attrs = (uint8_t)(_curAttrs | (w == 2 ? ILX_ATTR_WIDE : 0));

    if (w == 2 && _curX + 1 < _cols) {
        ILXCell *cont = &row[_curX + 1];
        cont->ch = 0;
        cont->fg = _curFg;
        cont->bg = _curBg;
        cont->attrs = (uint8_t)(_curAttrs | ILX_ATTR_WIDE_CONT);
        if (_curX + 2 >= _cols) {
            _curX = _cols - 1;
            _wrapNext = _autoWrap;
        } else {
            _curX += 2;
        }
    } else {
        if (_curX + 1 >= _cols) {
            _wrapNext = _autoWrap;
        } else {
            _curX++;
        }
    }
}

- (void)applySGR {
    const ILXThemePalette *pal = [[ILXSettings shared] currentPalette];
    if (_csiCount == 0) {
        _curFg = ILX_COLOR_DEFAULT_FG;
        _curBg = ILX_COLOR_DEFAULT_BG;
        _curFgAnsi = -1;
        _curAttrs = 0;
        return;
    }
    for (int i = 0; i < _csiCount; i++) {
        int p = _csiParams[i];
        if (p == 0) { _curFg = ILX_COLOR_DEFAULT_FG; _curBg = ILX_COLOR_DEFAULT_BG; _curFgAnsi = -1; _curAttrs = 0; }
        else if (p == 1)  {
            _curAttrs |= ILX_ATTR_BOLD;
            if (_curFgAnsi >= 0 && _curFgAnsi < 8) _curFg = ilx_ansi_color(_curFgAnsi + 8, pal);
        }
        else if (p == 2)  { _curAttrs |= ILX_ATTR_DIM; }
        else if (p == 4)  { _curAttrs |= ILX_ATTR_UNDERLINE; }
        else if (p == 7)  { _curAttrs |= ILX_ATTR_INVERSE; }
        else if (p == 22) {
            _curAttrs &= ~(ILX_ATTR_BOLD | ILX_ATTR_DIM);
            if (_curFgAnsi >= 0 && _curFgAnsi < 8) _curFg = ilx_ansi_color(_curFgAnsi, pal);
        }
        else if (p == 24) { _curAttrs &= ~ILX_ATTR_UNDERLINE; }
        else if (p == 27) { _curAttrs &= ~ILX_ATTR_INVERSE; }
        else if (p >= 30 && p <= 37)  {
            _curFgAnsi = (int8_t)(p - 30);
            _curFg = ilx_ansi_color(_curFgAnsi + ((_curAttrs & ILX_ATTR_BOLD) ? 8 : 0), pal);
        }
        else if (p == 39)             { _curFg = ILX_COLOR_DEFAULT_FG; _curFgAnsi = -1; }
        else if (p >= 40 && p <= 47)  { _curBg = ilx_ansi_color(p - 40, pal); }
        else if (p == 49)             { _curBg = ILX_COLOR_DEFAULT_BG; }
        else if (p >= 90 && p <= 97)  { _curFgAnsi = -1; _curFg = ilx_ansi_color(p - 90 + 8, pal); }
        else if (p >= 100 && p <= 107){ _curBg = ilx_ansi_color(p - 100 + 8, pal); }
        else if ((p == 38 || p == 48) && i + 1 < _csiCount) {
            BOOL isFg = (p == 38);
            int mode = _csiParams[++i];
            if (mode == 5 && i + 1 < _csiCount) {
                uint32_t col = ilx_ansi_color(_csiParams[++i], pal);
                if (isFg) { _curFg = col; _curFgAnsi = -1; } else _curBg = col;
            } else if (mode == 2 && i + 3 < _csiCount) {
                uint32_t r = (uint32_t)(_csiParams[++i] & 0xFF);
                uint32_t g = (uint32_t)(_csiParams[++i] & 0xFF);
                uint32_t b = (uint32_t)(_csiParams[++i] & 0xFF);
                uint32_t col = 0xFF000000U | (r << 16) | (g << 8) | b;
                if (isFg) { _curFg = col; _curFgAnsi = -1; } else _curBg = col;
            }
        }
    }
}

- (void)saveCursorState {
    _savedX = _curX;
    _savedY = _curY;
    _savedFg = _curFg;
    _savedBg = _curBg;
    _savedFgAnsi = _curFgAnsi;
    _savedAttrs = _curAttrs;
    _savedG0 = _charsetG0;
    _savedG1 = _charsetG1;
    _savedGL = _activeGL;
    _savedWrapNext = _wrapNext;
}

- (void)restoreCursorState {
    _curX = MAX(0, MIN(_savedX, _cols - 1));
    _curY = MAX(0, MIN(_savedY, _rows - 1));
    _curFg = _savedFg;
    _curBg = _savedBg;
    _curFgAnsi = _savedFgAnsi;
    _curAttrs = _savedAttrs;
    _charsetG0 = _savedG0;
    _charsetG1 = _savedG1;
    _activeGL = _savedGL;
    _wrapNext = _savedWrapNext;
}

- (int)csiParam:(int)idx def:(int)d {
    if (idx >= _csiCount || _csiParams[idx] == 0) return d;
    return _csiParams[idx];
}

- (void)dispatchCSI:(uint8_t)cmd {
    if (_csiHasVal && _csiCount < 16) _csiParams[_csiCount++] = _csiCur;
    ILXCell *g = _useAlt ? _altGrid : _grid;

    if (_csiPrivate) {
        if (cmd == 'h' || cmd == 'l') {
            BOOL on = (cmd == 'h');
            for (int i = 0; i < MAX(1, _csiCount); i++) {
                int p = (_csiCount > 0) ? _csiParams[i] : 0;
                if (p == 1) _appCursorKeys = on;
                else if (p == 7) _autoWrap = on;
                else if (p == 25) _cursorVisible = on;
                else if (p == 2004) _bracketedPaste = on;
                else if (p == 1048) {
                    if (on) [self saveCursorState];
                    else    [self restoreCursorState];
                } else if (p == 1049 || p == 47 || p == 1047) {
                    if (on && !_useAlt) {
                        if (p == 1049) [self saveCursorState];
                        _altCurX = _curX; _altCurY = _curY;
                        _useAlt = YES;
                        _scrollPos = 0.0;
                        _wrapNext = NO;
                        [self stopMomentum];
                        for (int y = 0; y < _rows; y++) [self clearRow:_altGrid row:y cols:_cols];
                        _curX = 0; _curY = 0;
                    } else if (!on && _useAlt) {
                        _useAlt = NO;
                        _wrapNext = NO;
                        if (p == 1049) [self restoreCursorState];
                        else {
                            _curX = MIN(_altCurX, _cols - 1);
                            _curY = MIN(_altCurY, _rows - 1);
                        }
                    }
                }
            }
        }
        return;
    }

    switch (cmd) {
    case 'A': _wrapNext = NO; _curY = MAX(_scrollTop, _curY - [self csiParam:0 def:1]); break;
    case 'B': _wrapNext = NO; _curY = MIN(_scrollBot, _curY + [self csiParam:0 def:1]); break;
    case 'C': _wrapNext = NO; _curX = MIN(_cols - 1, _curX + [self csiParam:0 def:1]); break;
    case 'D': _wrapNext = NO; _curX = MAX(0, _curX - [self csiParam:0 def:1]); break;
    case 'E': _wrapNext = NO; _curY = MIN(_scrollBot, _curY + [self csiParam:0 def:1]); _curX = 0; break;
    case 'F': _wrapNext = NO; _curY = MAX(_scrollTop, _curY - [self csiParam:0 def:1]); _curX = 0; break;
    case 'G':
    case '`': _wrapNext = NO; _curX = MAX(0, MIN(_cols - 1, [self csiParam:0 def:1] - 1)); break;
    case 'a': _wrapNext = NO; _curX = MIN(_cols - 1, _curX + [self csiParam:0 def:1]); break;
    case 'd': _wrapNext = NO; _curY = MAX(0, MIN(_rows - 1, [self csiParam:0 def:1] - 1)); break;
    case 'e': _wrapNext = NO; _curY = MIN(_rows - 1, _curY + [self csiParam:0 def:1]); break;
    case 'Z': {
        _wrapNext = NO;
        int n = [self csiParam:0 def:1];
        for (int i = 0; i < n && _curX > 0; i++) {
            _curX = ((_curX - 1) / 8) * 8;
        }
        break;
    }
    case 'H': case 'f': {
        _wrapNext = NO;
        int r = [self csiParam:0 def:1] - 1;
        int c = [self csiParam:1 def:1] - 1;
        _curY = MAX(0, MIN(_rows - 1, r));
        _curX = MAX(0, MIN(_cols - 1, c));
        break;
    }
    case 'b': { /* REP: repeat preceding graphic character n times (ncurses 6.4+ xterm-256color) */
        int n = [self csiParam:0 def:1];
        int limit = _cols * _rows;
        if (n > limit) n = limit;
        uint32_t cp = _lastGraphicCp ? _lastGraphicCp : ' ';
        for (int i = 0; i < n; i++) [self putCodepoint:cp];
        break;
    }
    case 'h':
    case 'l': {
        BOOL on = (cmd == 'h');
        for (int i = 0; i < MAX(1, _csiCount); i++) {
            int p = (_csiCount > 0) ? _csiParams[i] : 0;
            if (p == 4) _insertMode = on;
        }
        break;
    }
    case 'J': {
        _wrapNext = NO;
        int mode = (_csiCount > 0) ? _csiParams[0] : 0;
        ILXCell b = [self blankCell];
        if (mode == 2 || mode == 3) {
            for (int y = 0; y < _rows; y++) [self clearRow:g row:y cols:_cols];
            if (mode == 3) { _sbCount = 0; _sbHead = 0; _scrollPos = 0.0; }
        } else if (mode == 0) {
            for (int x = _curX; x < _cols; x++) g[_curY * _cols + x] = b;
            for (int y = _curY + 1; y < _rows; y++) [self clearRow:g row:y cols:_cols];
        } else if (mode == 1) {
            for (int y = 0; y < _curY; y++) [self clearRow:g row:y cols:_cols];
            for (int x = 0; x <= _curX; x++) g[_curY * _cols + x] = b;
        }
        break;
    }
    case 'K': {
        _wrapNext = NO;
        int mode = (_csiCount > 0) ? _csiParams[0] : 0;
        ILXCell b = [self blankCell];
        int start = (mode == 0) ? _curX : 0;
        int end   = (mode == 1) ? _curX + 1 : _cols;
        for (int x = start; x < end; x++) g[_curY * _cols + x] = b;
        break;
    }
    case 'P': {
        _wrapNext = NO;
        int n = MIN([self csiParam:0 def:1], _cols - _curX);
        ILXCell *row = g + _curY * _cols;
        memmove(row + _curX, row + _curX + n, (size_t)(_cols - _curX - n) * sizeof(ILXCell));
        ILXCell b = [self blankCell];
        for (int x = _cols - n; x < _cols; x++) row[x] = b;
        break;
    }
    case '@': {
        _wrapNext = NO;
        int n = MIN([self csiParam:0 def:1], _cols - _curX);
        ILXCell *row = g + _curY * _cols;
        memmove(row + _curX + n, row + _curX, (size_t)(_cols - _curX - n) * sizeof(ILXCell));
        ILXCell b = [self blankCell];
        for (int x = _curX; x < _curX + n; x++) row[x] = b;
        break;
    }
    case 'X': {
        _wrapNext = NO;
        int n = MIN([self csiParam:0 def:1], _cols - _curX);
        ILXCell b = [self blankCell];
        for (int x = _curX; x < _curX + n; x++) g[_curY * _cols + x] = b;
        break;
    }
    case 'L': {
        _wrapNext = NO;
        int oldTop = _scrollTop;
        _scrollTop = _curY;
        [self scrollDownLines:[self csiParam:0 def:1]];
        _scrollTop = oldTop;
        break;
    }
    case 'M': {
        _wrapNext = NO;
        int oldTop = _scrollTop;
        _scrollTop = _curY;
        [self scrollUpLines:[self csiParam:0 def:1]];
        _scrollTop = oldTop;
        break;
    }
    case 'S': _wrapNext = NO; [self scrollUpLines:[self csiParam:0 def:1]]; break;
    case 'T': _wrapNext = NO; [self scrollDownLines:[self csiParam:0 def:1]]; break;
    case 'r': {
        _wrapNext = NO;
        int top = [self csiParam:0 def:1] - 1;
        int bot = [self csiParam:1 def:_rows] - 1;
        if (top >= 0 && bot < _rows && top < bot) { _scrollTop = top; _scrollBot = bot; }
        else { _scrollTop = 0; _scrollBot = _rows - 1; }
        _curX = 0; _curY = 0;
        break;
    }
    case 'm': [self applySGR]; break;
    case 's': [self saveCursorState]; break;
    case 'u': [self restoreCursorState]; break;
    case 'c': {
        if ((_csiCount == 0 || _csiParams[0] == 0) && self.onInput) {
            const char *da = "\x1b[?62;22c";
            self.onInput([NSData dataWithBytes:da length:strlen(da)]);
        }
        break;
    }
    case 'n': {
        if (_csiCount > 0 && _csiParams[0] == 6 && self.onInput) {
            NSString *rsp = [NSString stringWithFormat:@"\x1b[%d;%dR", _curY + 1, _curX + 1];
            self.onInput([rsp dataUsingEncoding:NSUTF8StringEncoding]);
        }
        break;
    }
    default: break;
    }
}

- (void)feedByte:(uint8_t)b {
    switch (_state) {
    case ILXStateNormal:
        if (_utf8Left > 0) {
            if ((b & 0xC0) == 0x80) {
                _utf8Code = (_utf8Code << 6) | (b & 0x3F);
                if (--_utf8Left == 0) [self putCodepoint:_utf8Code];
                return;
            }
            _utf8Left = 0;
        }
        if (b == 0x1B) { _state = ILXStateEsc; return; }
        if (b == 0x0E) { _activeGL = 1; return; } /* SO: Shift Out -> G1 */
        if (b == 0x0F) { _activeGL = 0; return; } /* SI: Shift In  -> G0 */
        if (b == '\r') { _curX = 0; _wrapNext = NO; return; }
        if (b == '\n' || b == '\v' || b == '\f') {
            _wrapNext = NO;
            if (_curY == _scrollBot) [self scrollUpLines:1];
            else if (_curY < _rows - 1) _curY++;
            return;
        }
        if (b == '\b') { _wrapNext = NO; if (_curX > 0) _curX--; return; }
        if (b == '\t') {
            _wrapNext = NO;
            int next = (_curX + 8) & ~7;
            _curX = MIN(_cols - 1, next);
            return;
        }
        if (b < 0x20 || b == 0x7F) return;
        if (b < 0x80) {
            int cs = (_activeGL == 1) ? _charsetG1 : _charsetG0;
            uint32_t cp = (cs == 1 && b >= 0x60 && b <= 0x7E) ? ilx_dec_special_graphics(b) : (uint32_t)b;
            [self putCodepoint:cp];
            return;
        }
        if ((b & 0xE0) == 0xC0)      { _utf8Code = b & 0x1F; _utf8Left = 1; }
        else if ((b & 0xF0) == 0xE0) { _utf8Code = b & 0x0F; _utf8Left = 2; }
        else if ((b & 0xF8) == 0xF0) { _utf8Code = b & 0x07; _utf8Left = 3; }
        return;

    case ILXStateEsc:
        if (b == '[') {
            _state = ILXStateCSI;
            _csiCount = 0; _csiCur = 0; _csiHasVal = NO; _csiPrivate = NO;
            memset(_csiParams, 0, sizeof _csiParams);
        } else if (b == ']') {
            _state = ILXStateOSC;
        } else if (b == '(' || b == ')' || b == '*' || b == '+') {
            _charsetTarget = (b == ')') ? 1 : ((b == '(') ? 0 : -1);
            _state = ILXStateCharset;
        } else if (b == '7') {
            [self saveCursorState]; _state = ILXStateNormal;
        } else if (b == '8') {
            [self restoreCursorState]; _state = ILXStateNormal;
        } else if (b == 'D') { /* IND: Index */
            _wrapNext = NO;
            if (_curY == _scrollBot) [self scrollUpLines:1];
            else if (_curY < _rows - 1) _curY++;
            _state = ILXStateNormal;
        } else if (b == 'E') { /* NEL: Next Line */
            _wrapNext = NO;
            _curX = 0;
            if (_curY == _scrollBot) [self scrollUpLines:1];
            else if (_curY < _rows - 1) _curY++;
            _state = ILXStateNormal;
        } else if (b == 'M') { /* RI: Reverse Index */
            _wrapNext = NO;
            if (_curY == _scrollTop) [self scrollDownLines:1];
            else if (_curY > 0) _curY--;
            _state = ILXStateNormal;
        } else if (b == 'c') { /* RIS: Full Reset */
            [self clearTerminal];
        } else {
            _state = ILXStateNormal;
        }
        return;

    case ILXStateCharset:
        if (_charsetTarget == 0) _charsetG0 = (b == '0') ? 1 : 0;
        else if (_charsetTarget == 1) _charsetG1 = (b == '0') ? 1 : 0;
        _state = ILXStateNormal;
        return;

    case ILXStateOSC:
        if (b == 0x07) _state = ILXStateNormal;
        else if (b == 0x1B) _state = ILXStateOSCEsc;
        return;

    case ILXStateOSCEsc:
        _state = ILXStateNormal;
        return;

    case ILXStateCSI:
        if (b == '?' || b == '>' || b == '=') { _csiPrivate = YES; return; }
        if (b >= '0' && b <= '9') { _csiCur = _csiCur * 10 + (b - '0'); _csiHasVal = YES; return; }
        if (b == ';' || b == ':') {
            if (_csiCount < 16) _csiParams[_csiCount++] = _csiHasVal ? _csiCur : 0;
            _csiCur = 0; _csiHasVal = NO;
            return;
        }
        if (b >= 0x20 && b <= 0x2F) return;
        if (b >= 0x40 && b <= 0x7E) [self dispatchCSI:b];
        _state = ILXStateNormal;
        return;
    }
}

- (void)feedData:(NSData *)data {
    const uint8_t *p = (const uint8_t *)data.bytes;
    NSUInteger n = data.length;
    if (!n) return;
    /* Only snap to bottom if user isn't actively inspecting scrollback / selecting */
    if (_scrollPos < 1.0 && !_hasSelection) {
        _scrollPos = 0.0;
        [self stopMomentum];
    }
    _lastActivityTime = CACurrentMediaTime();
    _cursorBlinkOn = YES;
    for (NSUInteger i = 0; i < n; i++) [self feedByte:p[i]];
    [self setNeedsDisplay];
}

- (void)feedUTF8String:(NSString *)str {
    NSData *d = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (d) [self feedData:d];
}

#pragma mark - Logical Line Lookup (Scrollback + Active Grid)

- (const ILXCell *)logicalRow:(int)logicalLine {
    if (_useAlt) {
        if (logicalLine < 0 || logicalLine >= _rows) return NULL;
        return _altGrid + logicalLine * _cols;
    }
    if (logicalLine < 0 || logicalLine >= _sbCount + _rows) return NULL;
    if (logicalLine < _sbCount) {
        int ringIdx = (_sbHead - _sbCount + logicalLine + _sbMax * 2) % _sbMax;
        return _scrollback + ringIdx * _sbCols;
    }
    int gridRow = logicalLine - _sbCount;
    return _grid + gridRow * _cols;
}

- (int)topLogicalLineForScrollOffset:(int)intScroll {
    if (_useAlt) return 0;
    return _sbCount - intScroll;
}

- (uint32_t)resolveColor:(uint32_t)c palette:(const ILXThemePalette *)pal {
    if (c == ILX_COLOR_DEFAULT_FG) return pal->fg;
    if (c == ILX_COLOR_DEFAULT_BG) return pal->bg;
    return c;
}

#pragma mark - High-Precision CoreText Drawing

- (BOOL)drawBoxDrawingGlyph:(uint32_t)cp atX:(CGFloat)x y:(CGFloat)y color:(uint32_t)argb alpha:(CGFloat)alpha ctx:(CGContextRef)ctx {
    /* Seamless pixel-aligned single-line box drawing (U+2500..U+253C) */
    int mask = 0; /* bit0=L, bit1=R, bit2=U, bit3=D */
    switch (cp) {
    case 0x2500: mask = 1 | 2; break;          /* ─ */
    case 0x2502: mask = 4 | 8; break;          /* │ */
    case 0x250C: mask = 2 | 8; break;          /* ┌ */
    case 0x2510: mask = 1 | 8; break;          /* ┐ */
    case 0x2514: mask = 2 | 4; break;          /* └ */
    case 0x2518: mask = 1 | 4; break;          /* ┘ */
    case 0x251C: mask = 2 | 4 | 8; break;      /* ├ */
    case 0x2524: mask = 1 | 4 | 8; break;      /* ┤ */
    case 0x252C: mask = 1 | 2 | 8; break;      /* ┬ */
    case 0x2534: mask = 1 | 2 | 4; break;      /* ┴ */
    case 0x253C: mask = 1 | 2 | 4 | 8; break;  /* ┼ */
    default: return NO;
    }
    CGFloat cx = x + _cellW * 0.5;
    CGFloat cy = y + _cellH * 0.5;
    CGFloat lw = MAX(1.0, _fontSize * 0.085);
    CGContextSaveGState(ctx);
    CGContextSetStrokeColorWithColor(ctx, ilx_uicolor_alpha(argb, alpha).CGColor);
    CGContextSetLineWidth(ctx, lw);
    CGContextSetLineCap(ctx, kCGLineCapButt);
    if (mask & 1) { CGContextMoveToPoint(ctx, x, cy); CGContextAddLineToPoint(ctx, cx + lw * 0.5, cy); }
    if (mask & 2) { CGContextMoveToPoint(ctx, cx - lw * 0.5, cy); CGContextAddLineToPoint(ctx, x + _cellW + 0.5, cy); }
    if (mask & 4) { CGContextMoveToPoint(ctx, cx, y); CGContextAddLineToPoint(ctx, cx, cy + lw * 0.5); }
    if (mask & 8) { CGContextMoveToPoint(ctx, cx, cy - lw * 0.5); CGContextAddLineToPoint(ctx, cx, y + _cellH + 0.5); }
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
    return YES;
}

- (void)drawNonASCIIGlyph:(uint32_t)cp atX:(CGFloat)x baselineY:(CGFloat)baselineY
                    color:(uint32_t)argb bold:(BOOL)bold ctx:(CGContextRef)ctx {
    NSString *s;
    if (cp < 0x10000) {
        unichar u = (unichar)cp;
        s = [NSString stringWithCharacters:&u length:1];
    } else {
        uint32_t v = cp - 0x10000;
        unichar pair[2] = { (unichar)(0xD800 + (v >> 10)), (unichar)(0xDC00 + (v & 0x3FF)) };
        s = [NSString stringWithCharacters:pair length:2];
    }
    NSDictionary *attrs = @{
        NSFontAttributeName: bold ? _boldFont : _font,
        NSForegroundColorAttributeName: ilx_uicolor(argb),
    };
    NSAttributedString *as = [[NSAttributedString alloc] initWithString:s attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
    if (!line) return;
    CGContextSaveGState(ctx);
    CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1.0, -1.0));
    CGContextSetTextPosition(ctx, x, baselineY);
    CTLineDraw(line, ctx);
    CGContextRestoreGState(ctx);
    CFRelease(line);
}

- (void)drawRect:(CGRect)rect {
    CGContextRef ctx = UIGraphicsGetCurrentContext();
    if (!ctx || !_grid || !_ctFont) return;

    ILXSettings *cfg = [ILXSettings shared];
    const ILXThemePalette *pal = [cfg currentPalette];

    [ilx_uicolor(pal->bg) setFill];
    CGContextFillRect(ctx, rect);

    int intScroll = _useAlt ? 0 : (int)floor(_scrollPos);
    CGFloat fracLines = _useAlt ? 0.0 : (_scrollPos - (CGFloat)intScroll);
    CGFloat fracPx = fracLines * _cellH;
    int topLogical = [self topLogicalLineForScrollOffset:intScroll];

    /* Ordered selection bounds */
    ILXGridPos sLo = _selStart, sHi = _selEnd;
    if (_hasSelection && ilx_pos_cmp(sLo, sHi) > 0) {
        ILXGridPos tmp = sLo; sLo = sHi; sHi = tmp;
    }

    /* Draw 1 extra top row (-1) when scrolled fractionally so text slides smoothly pixel-by-pixel */
    int firstRow = (fracPx > 0.01) ? -1 : 0;
    int lastRow  = _rows;

    CGGlyph glyphs[256];
    CGPoint positions[256];

    for (int screenY = firstRow; screenY <= lastRow; screenY++) {
        int logicalLine = topLogical + screenY;
        const ILXCell *row = [self logicalRow:logicalLine];
        if (!row) continue;

        CGFloat py = _padY + screenY * _cellH + fracPx;
        if (py + _cellH < rect.origin.y || py > CGRectGetMaxY(rect)) continue;
        CGFloat baselineY = py + _ascent + 0.5;

        /* 1. Cell backgrounds + selection highlight */
        for (int x = 0; x < _cols; x++) {
            ILXCell c = row[x];
            if (c.attrs & ILX_ATTR_WIDE_CONT) continue;
            int span = (c.attrs & ILX_ATTR_WIDE) ? 2 : 1;
            uint32_t rawBg = (c.attrs & ILX_ATTR_INVERSE) ? c.fg : c.bg;
            uint32_t bg = [self resolveColor:rawBg palette:pal];
            if (bg != pal->bg) {
                [ilx_uicolor(bg) setFill];
                CGContextFillRect(ctx, CGRectMake(_padX + x * _cellW, py, span * _cellW + 0.5, _cellH + 0.5));
            }
            if (_hasSelection) {
                ILXGridPos p = { logicalLine, x };
                if (ilx_pos_cmp(p, sLo) >= 0 && ilx_pos_cmp(p, sHi) <= 0) {
                    [ilx_uicolor_alpha(pal->selection, 0.72) setFill];
                    CGContextFillRect(ctx, CGRectMake(_padX + x * _cellW, py, span * _cellW + 0.5, _cellH + 0.5));
                }
            }
        }

        /* 2. Glyphs: fast exact-position CoreText runs for ASCII + CTLine fallback for CJK/Unicode */
        int x = 0;
        while (x < _cols) {
            ILXCell c = row[x];
            if ((c.attrs & ILX_ATTR_WIDE_CONT) || c.ch == 0 || c.ch == ' ') { x++; continue; }

            uint32_t rawFg = (c.attrs & ILX_ATTR_INVERSE) ? c.bg : c.fg;
            uint32_t fg = [self resolveColor:rawFg palette:pal];
            BOOL isBold = (c.attrs & ILX_ATTR_BOLD) != 0;
            BOOL isUnderline = (c.attrs & ILX_ATTR_UNDERLINE) != 0;
            CGFloat alpha = (c.attrs & ILX_ATTR_DIM) ? 0.62 : 1.0;

            if (c.ch >= 0x21 && c.ch <= 0x7E) {
                /* Batch consecutive printable ASCII with identical style */
                int runStart = x;
                int count = 0;
                CTFontRef cf = isBold ? _ctBoldFont : _ctFont;
                while (x < _cols && count < 256) {
                    ILXCell cur = row[x];
                    if ((cur.attrs & ILX_ATTR_WIDE_CONT) || cur.ch < 0x21 || cur.ch > 0x7E) break;
                    uint32_t curRawFg = (cur.attrs & ILX_ATTR_INVERSE) ? cur.bg : cur.fg;
                    uint32_t curFg = [self resolveColor:curRawFg palette:pal];
                    if (curFg != fg || ((cur.attrs & ILX_ATTR_BOLD) != 0) != isBold ||
                        ((cur.attrs & ILX_ATTR_UNDERLINE) != 0) != isUnderline ||
                        ((cur.attrs & ILX_ATTR_DIM) != 0) != (alpha < 1.0)) break;

                    UniChar u = (UniChar)cur.ch;
                    CGGlyph gl = 0;
                    if (!CTFontGetGlyphsForCharacters(cf, &u, &gl, 1)) break;
                    glyphs[count] = gl;
                    /* Notice inverted Y axis in UIKit CGContext when using CGAffineTransformScale(1, -1) */
                    positions[count] = CGPointMake(_padX + x * _cellW, -baselineY);
                    count++;
                    x++;
                }
                if (count > 0) {
                    CGContextSaveGState(ctx);
                    CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1.0, -1.0));
                    CGContextSetFillColorWithColor(ctx, ilx_uicolor_alpha(fg, alpha).CGColor);
                    CTFontDrawGlyphs(cf, glyphs, positions, (size_t)count, ctx);
                    CGContextRestoreGState(ctx);
                    if (isUnderline) {
                        [ilx_uicolor_alpha(fg, alpha) setFill];
                        CGContextFillRect(ctx, CGRectMake(_padX + runStart * _cellW, py + _cellH - 1.5, count * _cellW, 1.0));
                    }
                } else {
                    [self drawNonASCIIGlyph:c.ch atX:_padX + x * _cellW baselineY:baselineY color:fg bold:isBold ctx:ctx];
                    x++;
                }
            } else {
                int span = (c.attrs & ILX_ATTR_WIDE) ? 2 : 1;
                if (![self drawBoxDrawingGlyph:c.ch atX:_padX + x * _cellW y:py color:fg alpha:alpha ctx:ctx]) {
                    [self drawNonASCIIGlyph:c.ch atX:_padX + x * _cellW baselineY:baselineY color:fg bold:isBold ctx:ctx];
                }
                if (isUnderline) {
                    [ilx_uicolor_alpha(fg, alpha) setFill];
                    CGContextFillRect(ctx, CGRectMake(_padX + x * _cellW, py + _cellH - 1.5, span * _cellW, 1.0));
                }
                x += span;
            }
        }
    }

    /* 3. Crisp Cursor (drawn at exact cell coordinates, zero zoom drift) */
    if (_cursorVisible && _scrollPos < 0.5 && _cursorBlinkOn) {
        CGFloat cx = _padX + _curX * _cellW;
        CGFloat cy = _padY + _curY * _cellH + fracPx;
        ILXCell under = (_useAlt ? _altGrid : _grid)[_curY * _cols + _curX];
        int cwCells = (under.attrs & ILX_ATTR_WIDE) ? 2 : 1;
        CGFloat cw = cwCells * _cellW;

        ILXCursorStyle style = cfg.cursorStyle;
        UIColor *cursorColor = ilx_uicolor(pal->cursor);
        BOOL focused = self.isFirstResponder;

        if (!focused) {
            /* Hollow crisp frame when keyboard is dismissed */
            [cursorColor setStroke];
            CGContextSetLineWidth(ctx, 1.2);
            CGContextStrokeRect(ctx, CGRectMake(cx + 0.6, cy + 0.6, cw - 1.2, _cellH - 1.2));
        } else if (style == ILXCursorStyleBar) {
            [cursorColor setFill];
            UIBezierPath *bar = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx, cy + 1.0, 2.2, _cellH - 2.0) cornerRadius:1.1];
            [bar fill];
        } else if (style == ILXCursorStyleUnderline) {
            [cursorColor setFill];
            UIBezierPath *ul = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx, cy + _cellH - 2.6, cw, 2.2) cornerRadius:1.1];
            [ul fill];
        } else {
            /* Block cursor: solid accent + inverted glyph on top so letter is razor sharp */
            [cursorColor setFill];
            CGContextFillRect(ctx, CGRectMake(cx, cy, cw, _cellH));
            if (under.ch >= 0x21 && !(under.attrs & ILX_ATTR_WIDE_CONT)) {
                [self drawNonASCIIGlyph:under.ch atX:cx baselineY:cy + _ascent + 0.5 color:pal->bg bold:(under.attrs & ILX_ATTR_BOLD) != 0 ctx:ctx];
            }
        }
    }

    /* 4. IME Composing Marked-Text Pill (for Chinese Pinyin / Wubi / Handwriting) */
    if (_markedText.length > 0) {
        CGFloat cx = _padX + _curX * _cellW;
        CGFloat cy = _padY + _curY * _cellH + fracPx;
        NSDictionary *mAttrs = @{
            NSFontAttributeName: _font,
            NSForegroundColorAttributeName: ilx_uicolor(pal->fg),
            NSUnderlineStyleAttributeName: @(NSUnderlineStyleSingle),
        };
        CGSize msz = [_markedText sizeWithAttributes:mAttrs];
        CGFloat bw = msz.width + 12.0;
        CGFloat bh = _cellH + 6.0;
        CGFloat bx = MIN(cx, MAX(_padX, self.bounds.size.width - bw - _padX));
        CGFloat by = cy - 3.0;
        UIBezierPath *pill = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(bx, by, bw, bh) cornerRadius:5.0];
        [ilx_uicolor(pal->barBg) setFill];
        [pill fill];
        [ilx_uicolor(pal->cursor) setStroke];
        pill.lineWidth = 1.2;
        [pill stroke];
        [_markedText drawAtPoint:CGPointMake(bx + 6.0, by + 3.0) withAttributes:mAttrs];
    }

    /* 5. Selection Handles */
    if (_hasSelection) {
        UIColor *hColor = ilx_uicolor(pal->cursor);
        CGPoint p1 = [self pointForGridPos:sLo topLogical:topLogical fracPx:fracPx isEnd:NO];
        CGPoint p2 = [self pointForGridPos:sHi topLogical:topLogical fracPx:fracPx isEnd:YES];
        [self drawSelectionHandleAt:p1 topDot:YES color:hColor ctx:ctx];
        [self drawSelectionHandleAt:p2 topDot:NO  color:hColor ctx:ctx];
    }

    /* 6. Translucent Right-Edge Scrollbar Indicator */
    if (!_useAlt && _sbCount > 0 && (_scrollPos > 0.05 || _scrollBarAlpha > 0.02)) {
        CGFloat totalLines = (CGFloat)(_sbCount + _rows);
        CGFloat trackH = self.bounds.size.height - 16.0;
        CGFloat thumbH = MAX(28.0, trackH * ((CGFloat)_rows / totalLines));
        CGFloat ratio = 1.0 - (_scrollPos / (CGFloat)_sbCount); /* 0=top, 1=bottom */
        CGFloat thumbY = 8.0 + ratio * (trackH - thumbH);
        CGFloat alpha = MAX(0.35, _scrollBarAlpha) * 0.55;
        [[UIColor colorWithWhite:0.85 alpha:alpha] setFill];
        UIBezierPath *sb = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(self.bounds.size.width - 5.0, thumbY, 3.0, thumbH) cornerRadius:1.5];
        [sb fill];
    }
}

- (CGPoint)pointForGridPos:(ILXGridPos)pos topLogical:(int)topLogical fracPx:(CGFloat)fracPx isEnd:(BOOL)isEnd {
    int sy = pos.line - topLogical;
    CGFloat x = _padX + (pos.col + (isEnd ? 1 : 0)) * _cellW;
    CGFloat y = _padY + sy * _cellH + fracPx;
    return CGPointMake(x, y);
}

- (void)drawSelectionHandleAt:(CGPoint)pt topDot:(BOOL)topDot color:(UIColor *)color ctx:(CGContextRef)ctx {
    if (pt.y < -_cellH || pt.y > self.bounds.size.height + _cellH) return;
    [color setFill];
    CGContextFillRect(ctx, CGRectMake(pt.x - 1.0, pt.y, 2.0, _cellH));
    CGFloat dotY = topDot ? (pt.y - 5.0) : (pt.y + _cellH + 5.0);
    CGContextFillEllipseInRect(ctx, CGRectMake(pt.x - 5.0, dotY - 5.0, 10.0, 10.0));
}

#pragma mark - Smooth Momentum Scrolling (CADisplayLink)

- (void)startMomentumWithVelocity:(CGFloat)linesPerSec {
    [self stopMomentum];
    if (fabs(linesPerSec) < 2.0) {
        _scrollBarAlpha = 0.0;
        [self setNeedsDisplay];
        return;
    }
    _scrollVelocity = linesPerSec;
    _scrollBarAlpha = 1.0;
    _lastScrollTick = CACurrentMediaTime();
    self.scrollLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(onScrollTick:)];
    [self.scrollLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
}

- (void)stopMomentum {
    [self.scrollLink invalidate];
    self.scrollLink = nil;
    _scrollVelocity = 0.0;
}

- (void)onScrollTick:(CADisplayLink *)link {
    CFTimeInterval now = link.timestamp;
    CGFloat dt = (CGFloat)(now - _lastScrollTick);
    _lastScrollTick = now;
    if (dt <= 0 || dt > 0.1) dt = 1.0 / 60.0;

    _scrollPos += _scrollVelocity * dt;
    if (_scrollPos <= 0.0) {
        _scrollPos = 0.0;
        [self stopMomentum];
    } else if (_scrollPos >= (CGFloat)_sbCount) {
        _scrollPos = (CGFloat)_sbCount;
        [self stopMomentum];
    } else {
        /* Smooth iOS-like exponential decay normalized to 60Hz */
        _scrollVelocity *= pow(0.925, dt * 60.0);
        if (fabs(_scrollVelocity) < 0.35) {
            [self stopMomentum];
        }
    }
    if (!self.scrollLink) {
        _scrollBarAlpha = 0.0;
    }
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

#pragma mark - Selection, Copy & Paste

- (void)buildSelectionMenuBar {
    UIView *bar = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 268, 36)];
    bar.backgroundColor = [UIColor colorWithRed:0.14 green:0.16 blue:0.23 alpha:0.96];
    bar.layer.cornerRadius = 9.0;
    bar.layer.borderWidth = 0.7;
    bar.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
    bar.layer.shadowColor = [UIColor blackColor].CGColor;
    bar.layer.shadowOpacity = 0.45;
    bar.layer.shadowRadius = 8.0;
    bar.layer.shadowOffset = CGSizeMake(0, 3);
    bar.hidden = YES;

    NSArray<NSString *> *titles = @[@"Copy", @"Select All", @"Paste", @"Done"];
    SEL actions[4] = { @selector(onMenuCopy), @selector(onMenuSelectAll), @selector(onMenuPaste), @selector(clearSelection) };
    CGFloat w = bar.frame.size.width / 4.0;
    for (int i = 0; i < 4; i++) {
        UIButton *btn = [UIButton buttonWithType:UIButtonTypeSystem];
        btn.frame = CGRectMake(i * w, 0, w, 36);
        [btn setTitle:titles[i] forState:UIControlStateNormal];
        [btn setTitleColor:(i == 0 ? [UIColor colorWithRed:0.55 green:0.75 blue:1.0 alpha:1.0] : [UIColor whiteColor])
                  forState:UIControlStateNormal];
        btn.titleLabel.font = [UIFont systemFontOfSize:13 weight:(i == 0 ? UIFontWeightSemibold : UIFontWeightMedium)];
        [btn addTarget:self action:actions[i] forControlEvents:UIControlEventTouchUpInside];
        [bar addSubview:btn];
        if (i > 0) {
            UIView *sep = [[UIView alloc] initWithFrame:CGRectMake(i * w, 8, 0.5, 20)];
            sep.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.16];
            [bar addSubview:sep];
        }
    }
    [self addSubview:bar];
    self.selectionMenuBar = bar;
}

- (ILXGridPos)gridPosForPoint:(CGPoint)pt {
    int intScroll = _useAlt ? 0 : (int)floor(_scrollPos);
    CGFloat fracPx = _useAlt ? 0.0 : (_scrollPos - (CGFloat)intScroll) * _cellH;
    int topLogical = [self topLogicalLineForScrollOffset:intScroll];

    int sy = (int)floor((pt.y - _padY - fracPx) / _cellH);
    int col = (int)floor((pt.x - _padX) / _cellW);
    int maxLine = _useAlt ? (_rows - 1) : (_sbCount + _rows - 1);
    int line = MAX(0, MIN(maxLine, topLogical + sy));
    col = MAX(0, MIN(_cols - 1, col));
    ILXGridPos p = { line, col };
    return p;
}

- (void)selectWordAtPos:(ILXGridPos)pos {
    const ILXCell *row = [self logicalRow:pos.line];
    if (!row) return;
    int l = pos.col, r = pos.col;
    uint32_t ch = row[pos.col].ch;
    BOOL isWord = (ch != 0 && ch != ' ');
    if (isWord) {
        while (l > 0) {
            uint32_t c = row[l - 1].ch;
            if (c == 0 && (row[l - 1].attrs & ILX_ATTR_WIDE_CONT)) { l--; continue; }
            if (c == 0 || c == ' ') break;
            l--;
        }
        while (r + 1 < _cols) {
            uint32_t c = row[r + 1].ch;
            if (c == 0 && (row[r + 1].attrs & ILX_ATTR_WIDE_CONT)) { r++; continue; }
            if (c == 0 || c == ' ') break;
            r++;
        }
    }
    _hasSelection = YES;
    _selAnchor = pos;
    _selStart = (ILXGridPos){ pos.line, l };
    _selEnd   = (ILXGridPos){ pos.line, r };
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

- (void)clearSelection {
    _hasSelection = NO;
    _activeHandle = ILXDragHandleNone;
    self.selectionMenuBar.hidden = YES;
    [self setNeedsDisplay];
}

- (void)updateSelectionMenuPosition {
    if (!_hasSelection) {
        self.selectionMenuBar.hidden = YES;
        return;
    }
    int intScroll = _useAlt ? 0 : (int)floor(_scrollPos);
    CGFloat fracPx = _useAlt ? 0.0 : (_scrollPos - (CGFloat)intScroll) * _cellH;
    int topLogical = [self topLogicalLineForScrollOffset:intScroll];

    ILXGridPos sLo = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selStart : _selEnd;
    ILXGridPos sHi = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selEnd   : _selStart;
    CGPoint pLo = [self pointForGridPos:sLo topLogical:topLogical fracPx:fracPx isEnd:NO];
    CGPoint pHi = [self pointForGridPos:sHi topLogical:topLogical fracPx:fracPx isEnd:YES];

    CGFloat mw = self.selectionMenuBar.frame.size.width;
    CGFloat mh = self.selectionMenuBar.frame.size.height;
    CGFloat mx = MAX(8.0, MIN(self.bounds.size.width - mw - 8.0, (pLo.x + pHi.x) * 0.5 - mw * 0.5));
    CGFloat my = pLo.y - mh - 14.0;
    if (my < 6.0) my = MIN(self.bounds.size.height - mh - 6.0, pHi.y + _cellH + 14.0);
    self.selectionMenuBar.frame = CGRectMake(mx, my, mw, mh);
    self.selectionMenuBar.hidden = NO;
    [self bringSubviewToFront:self.selectionMenuBar];
}

- (NSString *)extractSelectedText {
    if (!_hasSelection) return @"";
    ILXGridPos sLo = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selStart : _selEnd;
    ILXGridPos sHi = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selEnd   : _selStart;

    NSMutableString *out = [NSMutableString string];
    for (int line = sLo.line; line <= sHi.line; line++) {
        const ILXCell *row = [self logicalRow:line];
        if (!row) continue;
        int c0 = (line == sLo.line) ? sLo.col : 0;
        int c1 = (line == sHi.line) ? sHi.col : (_cols - 1);
        NSMutableString *lineStr = [NSMutableString string];
        for (int c = c0; c <= c1 && c < _cols; c++) {
            ILXCell cell = row[c];
            if (cell.attrs & ILX_ATTR_WIDE_CONT) continue;
            uint32_t cp = cell.ch ? cell.ch : ' ';
            if (cp < 0x10000) {
                unichar u = (unichar)cp;
                [lineStr appendString:[NSString stringWithCharacters:&u length:1]];
            } else {
                uint32_t v = cp - 0x10000;
                unichar pair[2] = { (unichar)(0xD800 + (v >> 10)), (unichar)(0xDC00 + (v & 0x3FF)) };
                [lineStr appendString:[NSString stringWithCharacters:pair length:2]];
            }
        }
        /* Trim trailing spaces on each selected line */
        NSInteger endIdx = (NSInteger)lineStr.length;
        while (endIdx > 0 && [lineStr characterAtIndex:(NSUInteger)(endIdx - 1)] == ' ') endIdx--;
        [out appendString:[lineStr substringToIndex:(NSUInteger)endIdx]];
        if (line < sHi.line) [out appendString:@"\n"];
    }
    return out;
}

- (void)onMenuCopy {
    NSString *text = [self extractSelectedText];
    if (text.length > 0) {
        [UIPasteboard generalPasteboard].string = text;
        [self triggerHaptic];
    }
    [self clearSelection];
}

- (void)onMenuSelectAll {
    _hasSelection = YES;
    _selStart = (ILXGridPos){ _useAlt ? 0 : 0, 0 };
    _selEnd   = (ILXGridPos){ _useAlt ? (_rows - 1) : (_sbCount + _rows - 1), _cols - 1 };
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

- (void)onMenuPaste {
    [self clearSelection];
    [self pasteFromClipboard];
}

- (void)pasteFromClipboard {
    NSString *s = [UIPasteboard generalPasteboard].string;
    if (!s.length || !self.onInput) return;
    _scrollPos = 0.0;
    [self stopMomentum];
    NSString *norm = [s stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\r"];
    norm = [norm stringByReplacingOccurrencesOfString:@"\n" withString:@"\r"];
    if (_bracketedPaste) {
        NSString *wrapped = [NSString stringWithFormat:@"\x1b[200~%@\x1b[201~", norm];
        NSData *d = [wrapped dataUsingEncoding:NSUTF8StringEncoding];
        if (d) self.onInput(d);
    } else {
        NSData *d = [norm dataUsingEncoding:NSUTF8StringEncoding];
        if (d) self.onInput(d);
    }
    [self triggerHaptic];
}

#pragma mark - UITextInput & Chinese / UTF-8 IME Support

- (BOOL)canBecomeFirstResponder { return YES; }
- (BOOL)becomeFirstResponder {
    BOOL ok = [super becomeFirstResponder];
    _cursorBlinkOn = YES;
    _lastActivityTime = CACurrentMediaTime();
    [self setNeedsDisplay];
    return ok;
}
- (BOOL)resignFirstResponder {
    BOOL ok = [super resignFirstResponder];
    [self setNeedsDisplay];
    return ok;
}

- (UIKeyboardAppearance)keyboardAppearance { return UIKeyboardAppearanceDark; }
- (UITextAutocorrectionType)autocorrectionType { return UITextAutocorrectionTypeNo; }
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSpellCheckingType)spellCheckingType { return UITextSpellCheckingTypeNo; }
- (UITextSmartQuotesType)smartQuotesType { return UITextSmartQuotesTypeNo; }
- (UITextSmartDashesType)smartDashesType { return UITextSmartDashesTypeNo; }
- (UITextSmartInsertDeleteType)smartInsertDeleteType { return UITextSmartInsertDeleteTypeNo; }
- (UIView *)inputAccessoryView { return self.accessoryToolbar; }

- (BOOL)hasText { return YES; }

- (void)sendBytes:(const void *)bytes len:(NSUInteger)len {
    _scrollPos = 0.0;
    [self stopMomentum];
    _lastActivityTime = CACurrentMediaTime();
    _cursorBlinkOn = YES;
    if (self.onInput) self.onInput([NSData dataWithBytes:bytes length:len]);
}

- (void)sendCursorKey:(char)code {
    char seq[3] = { 0x1B, _appCursorKeys ? 'O' : '[', code };
    [self sendBytes:seq len:3];
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    BOOL handled = NO;
    if (@available(iOS 13.4, *)) {
        for (UIPress *press in presses) {
            UIKey *key = press.key;
            if (!key) continue;
            switch (key.keyCode) {
            case UIKeyboardHIDUsageKeyboardUpArrow:    [self sendCursorKey:'A']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardDownArrow:  [self sendCursorKey:'B']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardRightArrow: [self sendCursorKey:'C']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardLeftArrow:  [self sendCursorKey:'D']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardEscape:     { uint8_t e = 0x1B; [self sendBytes:&e len:1]; handled = YES; break; }
            case UIKeyboardHIDUsageKeyboardTab:        { uint8_t t = '\t'; [self sendBytes:&t len:1]; handled = YES; break; }
            case UIKeyboardHIDUsageKeyboardHome:       [self sendCursorKey:'H']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardEnd:        [self sendCursorKey:'F']; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardPageUp:     [self sendBytes:"\x1b[5~" len:4]; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardPageDown:   [self sendBytes:"\x1b[6~" len:4]; handled = YES; break;
            case UIKeyboardHIDUsageKeyboardDeleteForward: [self sendBytes:"\x1b[3~" len:4]; handled = YES; break;
            default: break;
            }
        }
    }
    if (!handled) [super pressesBegan:presses withEvent:event];
}

- (void)insertText:(NSString *)text {
    if (!text.length) return;
    if (_markedText.length > 0) {
        [self.inputDelegate textWillChange:self];
        [_markedText setString:@""];
        _markedSelectedRange = NSMakeRange(0, 0);
        [self.inputDelegate textDidChange:self];
    }
    [self clearSelection];
    if (self.ctrlArmed && text.length == 1) {
        unichar c = [text characterAtIndex:0];
        if (c >= 'a' && c <= 'z') c = (unichar)(c - 'a' + 1);
        else if (c >= 'A' && c <= 'Z') c = (unichar)(c - 'A' + 1);
        else if (c == '[') c = 27;
        else if (c == '\\') c = 28;
        else if (c == ']') c = 29;
        uint8_t b = (uint8_t)c;
        [self setCtrlArmedState:NO];
        [self sendBytes:&b len:1];
        return;
    }
    NSString *norm = [text stringByReplacingOccurrencesOfString:@"\n" withString:@"\r"];
    NSData *d = [norm dataUsingEncoding:NSUTF8StringEncoding];
    if (d) [self sendBytes:d.bytes len:d.length];
    [self setNeedsDisplay];
}

- (void)deleteBackward {
    if (_markedText.length > 0) {
        [self.inputDelegate textWillChange:self];
        NSRange r = [_markedText rangeOfComposedCharacterSequenceAtIndex:_markedText.length - 1];
        [_markedText deleteCharactersInRange:r];
        _markedSelectedRange = NSMakeRange(_markedText.length, 0);
        [self.inputDelegate textDidChange:self];
        [self setNeedsDisplay];
        return;
    }
    uint8_t del = 0x7F;
    [self sendBytes:&del len:1];
}

/* --- UITextInput protocol required methods for Chinese Pinyin / Wubi / Handwriting IME --- */

- (nullable NSString *)textInRange:(UITextRange *)range {
    ILXTextRange *r = (ILXTextRange *)range;
    if (!r || !_markedText.length) return @"";
    NSInteger s = MAX(0, MIN((NSInteger)_markedText.length, r.startPos.offset));
    NSInteger e = MAX(s, MIN((NSInteger)_markedText.length, r.endPos.offset));
    return [_markedText substringWithRange:NSMakeRange((NSUInteger)s, (NSUInteger)(e - s))];
}

- (void)replaceRange:(UITextRange *)range withText:(NSString *)text {
    (void)range;
    [self insertText:text ?: @""];
}

- (nullable UITextRange *)selectedTextRange {
    NSInteger loc = (NSInteger)_markedSelectedRange.location;
    NSInteger end = loc + (NSInteger)_markedSelectedRange.length;
    return [ILXTextRange rangeWithStart:loc end:end];
}

- (void)setSelectedTextRange:(nullable UITextRange *)selectedTextRange {
    ILXTextRange *r = (ILXTextRange *)selectedTextRange;
    if (!r) return;
    NSInteger s = MAX(0, MIN((NSInteger)_markedText.length, r.startPos.offset));
    NSInteger e = MAX(s, MIN((NSInteger)_markedText.length, r.endPos.offset));
    _markedSelectedRange = NSMakeRange((NSUInteger)s, (NSUInteger)(e - s));
}

- (nullable UITextRange *)markedTextRange {
    if (_markedText.length == 0) return nil;
    return [ILXTextRange rangeWithStart:0 end:(NSInteger)_markedText.length];
}

- (void)setMarkedText:(nullable NSString *)markedText selectedRange:(NSRange)selectedRange {
    [self.inputDelegate textWillChange:self];
    [_markedText setString:markedText ?: @""];
    NSUInteger loc = MIN(selectedRange.location, _markedText.length);
    NSUInteger len = MIN(selectedRange.length, _markedText.length - loc);
    _markedSelectedRange = NSMakeRange(loc, len);
    [self.inputDelegate textDidChange:self];
    [self setNeedsDisplay];
}

- (void)unmarkText {
    if (_markedText.length == 0) return;
    NSString *committed = [_markedText copy];
    [self.inputDelegate textWillChange:self];
    [_markedText setString:@""];
    _markedSelectedRange = NSMakeRange(0, 0);
    [self.inputDelegate textDidChange:self];
    NSData *d = [committed dataUsingEncoding:NSUTF8StringEncoding];
    if (d) [self sendBytes:d.bytes len:d.length];
    [self setNeedsDisplay];
}

- (UITextPosition *)beginningOfDocument { return [ILXTextPosition positionWithOffset:0]; }
- (UITextPosition *)endOfDocument       { return [ILXTextPosition positionWithOffset:(NSInteger)_markedText.length]; }

- (nullable UITextRange *)textRangeFromPosition:(UITextPosition *)fromPosition toPosition:(UITextPosition *)toPosition {
    ILXTextPosition *a = (ILXTextPosition *)fromPosition;
    ILXTextPosition *b = (ILXTextPosition *)toPosition;
    if (!a || !b) return nil;
    return [ILXTextRange rangeWithStart:MIN(a.offset, b.offset) end:MAX(a.offset, b.offset)];
}

- (nullable UITextPosition *)positionFromPosition:(UITextPosition *)position offset:(NSInteger)offset {
    ILXTextPosition *p = (ILXTextPosition *)position;
    if (!p) return nil;
    NSInteger n = p.offset + offset;
    if (n < 0 || n > (NSInteger)_markedText.length) return nil;
    return [ILXTextPosition positionWithOffset:n];
}

- (nullable UITextPosition *)positionFromPosition:(UITextPosition *)position inDirection:(UITextLayoutDirection)direction offset:(NSInteger)offset {
    NSInteger delta = (direction == UITextLayoutDirectionLeft || direction == UITextLayoutDirectionUp) ? -offset : offset;
    return [self positionFromPosition:position offset:delta];
}

- (NSComparisonResult)comparePosition:(UITextPosition *)position toPosition:(UITextPosition *)other {
    ILXTextPosition *a = (ILXTextPosition *)position;
    ILXTextPosition *b = (ILXTextPosition *)other;
    if (a.offset < b.offset) return NSOrderedAscending;
    if (a.offset > b.offset) return NSOrderedDescending;
    return NSOrderedSame;
}

- (NSInteger)offsetFromPosition:(UITextPosition *)from toPosition:(UITextPosition *)toPosition {
    ILXTextPosition *a = (ILXTextPosition *)from;
    ILXTextPosition *b = (ILXTextPosition *)toPosition;
    return b.offset - a.offset;
}

- (id<UITextInputTokenizer>)tokenizer { return self.ilxTokenizer; }

- (nullable UITextPosition *)positionWithinRange:(UITextRange *)range farthestInDirection:(UITextLayoutDirection)direction {
    ILXTextRange *r = (ILXTextRange *)range;
    return (direction == UITextLayoutDirectionLeft || direction == UITextLayoutDirectionUp) ? r.startPos : r.endPos;
}

- (nullable UITextRange *)characterRangeByExtendingPosition:(UITextPosition *)position inDirection:(UITextLayoutDirection)direction {
    ILXTextPosition *p = (ILXTextPosition *)position;
    if (direction == UITextLayoutDirectionLeft || direction == UITextLayoutDirectionUp) {
        return [ILXTextRange rangeWithStart:0 end:p.offset];
    }
    return [ILXTextRange rangeWithStart:p.offset end:(NSInteger)_markedText.length];
}

- (NSWritingDirection)baseWritingDirectionForPosition:(UITextPosition *)position inDirection:(UITextStorageDirection)direction {
    (void)position; (void)direction;
    return NSWritingDirectionLeftToRight;
}

- (void)setBaseWritingDirection:(NSWritingDirection)writingDirection forRange:(UITextRange *)range {
    (void)writingDirection; (void)range;
}

- (CGRect)firstRectForRange:(UITextRange *)range {
    (void)range;
    return CGRectMake(_padX + _curX * _cellW, _padY + _curY * _cellH, MAX(_cellW, 20.0), _cellH);
}

- (CGRect)caretRectForPosition:(UITextPosition *)position {
    (void)position;
    return CGRectMake(_padX + _curX * _cellW, _padY + _curY * _cellH, 2.0, _cellH);
}

- (NSArray<UITextSelectionRect *> *)selectionRectsForRange:(UITextRange *)range {
    (void)range;
    return @[];
}

- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point {
    (void)point;
    return [self endOfDocument];
}

- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point withinRange:(UITextRange *)range {
    (void)point; (void)range;
    return [self endOfDocument];
}

- (nullable UITextRange *)characterRangeAtPoint:(CGPoint)point {
    (void)point;
    return nil;
}

#pragma mark - Accessory Keyboard Toolbar

- (void)triggerHaptic {
    if ([ILXSettings shared].hapticFeedback) {
        [self.hapticGen impactOccurred];
    }
}

- (void)setCtrlArmedState:(BOOL)on {
    self.ctrlArmed = on;
    const ILXThemePalette *pal = [[ILXSettings shared] currentPalette];
    self.ctrlBtn.backgroundColor = on
        ? ilx_uicolor(pal->cursor)
        : [UIColor colorWithWhite:0.22 alpha:1.0];
}

- (void)buildAccessoryToolbar {
    const ILXThemePalette *pal = [[ILXSettings shared] currentPalette];
    UIScrollView *bar = [[UIScrollView alloc] initWithFrame:CGRectMake(0, 0, UIScreen.mainScreen.bounds.size.width, 40)];
    bar.backgroundColor = ilx_uicolor(pal->barBg);
    bar.showsHorizontalScrollIndicator = NO;
    bar.alwaysBounceHorizontal = YES;

    NSArray<NSArray *> *keys = @[
        @[@"ESC",   @"\x1b"],
        @[@"TAB",   @"\t"],
        @[@"CTRL",  @"__CTRL__"],
        @[@"^C",    @"\x03"],
        @[@"^D",    @"\x04"],
        @[@"PASTE", @"__PASTE__"],
        @[@"↑",     @"\x1b[A"],
        @[@"↓",     @"\x1b[B"],
        @[@"←",     @"\x1b[D"],
        @[@"→",     @"\x1b[C"],
        @[@"|",     @"|"],
        @[@"/",     @"/"],
        @[@"~",     @"~"],
        @[@"-",     @"-"],
        @[@"A-",    @"__FMINUS__"],
        @[@"A+",    @"__FPLUS__"],
        @[@"⌨",     @"__HIDE__"],
    ];

    CGFloat x = 6;
    for (NSUInteger i = 0; i < keys.count; i++) {
        NSString *title = keys[i][0];
        CGFloat bw = (title.length >= 5) ? 56 : (title.length > 2 ? 48 : 38);
        UIButton *btn = [UIButton buttonWithType:UIButtonTypeSystem];
        btn.frame = CGRectMake(x, 5, bw, 30);
        [btn setTitle:title forState:UIControlStateNormal];
        [btn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        btn.titleLabel.font = [UIFont monospacedSystemFontOfSize:12.5 weight:UIFontWeightMedium];
        btn.backgroundColor = [UIColor colorWithWhite:0.22 alpha:1.0];
        btn.layer.cornerRadius = 6;
        btn.tag = (NSInteger)i;
        [btn addTarget:self action:@selector(onAccessoryTap:) forControlEvents:UIControlEventTouchUpInside];
        [bar addSubview:btn];
        if ([title isEqualToString:@"CTRL"]) self.ctrlBtn = btn;
        x += bw + 5;
    }
    bar.contentSize = CGSizeMake(x + 4, 40);
    self.accessoryToolbar = bar;
}

- (void)onAccessoryTap:(UIButton *)sender {
    NSArray<NSString *> *seqs = @[
        @"\x1b", @"\t", @"__CTRL__", @"\x03", @"\x04", @"__PASTE__",
        @"__UP__", @"__DOWN__", @"__LEFT__", @"__RIGHT__",
        @"|", @"/", @"~", @"-", @"__FMINUS__", @"__FPLUS__", @"__HIDE__"
    ];
    if (sender.tag < 0 || sender.tag >= (NSInteger)seqs.count) return;
    [self triggerHaptic];
    NSString *s = seqs[(NSUInteger)sender.tag];
    if ([s isEqualToString:@"__CTRL__"]) {
        [self setCtrlArmedState:!self.ctrlArmed];
    } else if ([s isEqualToString:@"__PASTE__"]) {
        [self pasteFromClipboard];
    } else if ([s isEqualToString:@"__UP__"]) {
        [self sendCursorKey:'A'];
    } else if ([s isEqualToString:@"__DOWN__"]) {
        [self sendCursorKey:'B'];
    } else if ([s isEqualToString:@"__LEFT__"]) {
        [self sendCursorKey:'D'];
    } else if ([s isEqualToString:@"__RIGHT__"]) {
        [self sendCursorKey:'C'];
    } else if ([s isEqualToString:@"__FMINUS__"]) {
        self.fontSize = _fontSize - 1.0;
        [ILXSettings shared].fontSize = _fontSize;
    } else if ([s isEqualToString:@"__FPLUS__"]) {
        self.fontSize = _fontSize + 1.0;
        [ILXSettings shared].fontSize = _fontSize;
    } else if ([s isEqualToString:@"__HIDE__"]) {
        [self resignFirstResponder];
    } else {
        NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (d) [self sendBytes:d.bytes len:d.length];
    }
}

#pragma mark - Gestures (Tap, Double-Tap, Long-Press Selection, Smooth Pan, Pinch Zoom)

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer shouldReceiveTouch:(UITouch *)touch {
    if (!self.selectionMenuBar.hidden && [touch.view isDescendantOfView:self.selectionMenuBar]) {
        return NO;
    }
    return YES;
}

- (void)handleTap:(UITapGestureRecognizer *)tap {
    (void)tap;
    if (self.scrollLink) {
        [self stopMomentum];
        return;
    }
    if (_hasSelection) {
        [self clearSelection];
        return;
    }
    if (!self.isFirstResponder) [self becomeFirstResponder];
}

- (void)handleDoubleTap:(UITapGestureRecognizer *)tap {
    CGPoint pt = [tap locationInView:self];
    ILXGridPos pos = [self gridPosForPoint:pt];
    [self selectWordAtPos:pos];
    [self triggerHaptic];
}

- (void)stopSelectionAutoScroll {
    [self.selScrollLink invalidate];
    self.selScrollLink = nil;
    _selAutoScrollRate = 0.0;
}

- (void)updateSelectionAutoScrollForPoint:(CGPoint)pt {
    _selTouchPt = pt;
    CGFloat h = self.bounds.size.height;
    CGFloat edge = 46.0;
    CGFloat rate = 0.0;
    if (!_useAlt && _sbCount > 0) {
        if (pt.y < edge && _scrollPos < (CGFloat)_sbCount) {
            CGFloat t = MAX(0.0, MIN(1.0, (edge - pt.y) / edge));
            rate = 6.0 + t * 24.0; /* scroll up into older history */
        } else if (pt.y > h - edge && _scrollPos > 0.0) {
            CGFloat t = MAX(0.0, MIN(1.0, (pt.y - (h - edge)) / edge));
            rate = -(6.0 + t * 24.0); /* scroll down toward newer output */
        }
    }
    _selAutoScrollRate = rate;
    if (fabs(rate) > 0.1) {
        if (!self.selScrollLink) {
            _lastSelAutoTick = CACurrentMediaTime();
            self.selScrollLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(onSelAutoScrollTick:)];
            [self.selScrollLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        }
    } else {
        [self stopSelectionAutoScroll];
    }
}

- (void)onSelAutoScrollTick:(CADisplayLink *)link {
    CFTimeInterval now = link.timestamp;
    CGFloat dt = (CGFloat)(now - _lastSelAutoTick);
    _lastSelAutoTick = now;
    if (dt <= 0 || dt > 0.1) dt = 1.0 / 60.0;

    _scrollPos += _selAutoScrollRate * dt;
    if (_scrollPos <= 0.0) {
        _scrollPos = 0.0;
        [self stopSelectionAutoScroll];
    } else if (_scrollPos >= (CGFloat)_sbCount) {
        _scrollPos = (CGFloat)_sbCount;
        [self stopSelectionAutoScroll];
    }
    ILXGridPos pos = [self gridPosForPoint:_selTouchPt];
    if (_selDraggingLongPress) {
        _selStart = _selAnchor;
        _selEnd = pos;
    } else if (_activeHandle == ILXDragHandleStart) {
        _selStart = pos;
    } else if (_activeHandle == ILXDragHandleEnd) {
        _selEnd = pos;
    }
    [self updateSelectionMenuPosition];
    [self setNeedsDisplay];
}

- (void)handleLongPress:(UILongPressGestureRecognizer *)lp {
    CGPoint pt = [lp locationInView:self];
    ILXGridPos pos = [self gridPosForPoint:pt];
    if (lp.state == UIGestureRecognizerStateBegan) {
        [self stopMomentum];
        _selDraggingLongPress = YES;
        [self selectWordAtPos:pos];
        [self triggerHaptic];
    } else if (lp.state == UIGestureRecognizerStateChanged) {
        _selStart = _selAnchor;
        _selEnd = pos;
        [self updateSelectionAutoScrollForPoint:pt];
        [self updateSelectionMenuPosition];
        [self setNeedsDisplay];
    } else {
        _selDraggingLongPress = NO;
        [self stopSelectionAutoScroll];
    }
}

- (void)handlePan:(UIPanGestureRecognizer *)pan {
    CGPoint pt = [pan locationInView:self];

    /* If text is selected and user grabs near a handle, drag that handle cleanly */
    if (_hasSelection) {
        if (pan.state == UIGestureRecognizerStateBegan) {
            int intScroll = _useAlt ? 0 : (int)floor(_scrollPos);
            CGFloat fracPx = _useAlt ? 0.0 : (_scrollPos - (CGFloat)intScroll) * _cellH;
            int topLogical = [self topLogicalLineForScrollOffset:intScroll];
            ILXGridPos sLo = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selStart : _selEnd;
            ILXGridPos sHi = (ilx_pos_cmp(_selStart, _selEnd) <= 0) ? _selEnd   : _selStart;
            CGPoint p1 = [self pointForGridPos:sLo topLogical:topLogical fracPx:fracPx isEnd:NO];
            CGPoint p2 = [self pointForGridPos:sHi topLogical:topLogical fracPx:fracPx isEnd:YES];
            CGFloat d1 = hypot(pt.x - p1.x, pt.y - (p1.y + _cellH * 0.5));
            CGFloat d2 = hypot(pt.x - p2.x, pt.y - (p2.y + _cellH * 0.5));
            if (d1 < 48.0 || d2 < 48.0) {
                _selStart = sLo;
                _selEnd = sHi;
                _activeHandle = (d1 <= d2) ? ILXDragHandleStart : ILXDragHandleEnd;
                return;
            }
            _activeHandle = ILXDragHandleNone;
        }
        if (_activeHandle != ILXDragHandleNone) {
            ILXGridPos pos = [self gridPosForPoint:pt];
            if (_activeHandle == ILXDragHandleStart) _selStart = pos;
            else _selEnd = pos;
            if (pan.state == UIGestureRecognizerStateEnded || pan.state == UIGestureRecognizerStateCancelled) {
                _activeHandle = ILXDragHandleNone;
                [self stopSelectionAutoScroll];
            } else {
                [self updateSelectionAutoScrollForPoint:pt];
            }
            [self updateSelectionMenuPosition];
            [self setNeedsDisplay];
            return;
        }
    }

    /* Smooth scrolling (normal buffer) or arrow-key scroll (alternate screen: vim/less/htop) */
    if (pan.state == UIGestureRecognizerStateBegan) {
        [self stopMomentum];
        _altWheelAccum = 0.0;
        _scrollBarAlpha = 1.0;
    } else if (pan.state == UIGestureRecognizerStateChanged) {
        CGPoint tr = [pan translationInView:self];
        [pan setTranslation:CGPointZero inView:self];
        if (_useAlt) {
            _altWheelAccum += tr.y;
            int steps = (int)(_altWheelAccum / _cellH);
            if (steps != 0) {
                _altWheelAccum -= steps * _cellH;
                char code = (steps > 0) ? 'A' : 'B';
                int count = abs(steps);
                for (int i = 0; i < count; i++) [self sendCursorKey:code];
            }
        } else {
            _scrollPos += tr.y / _cellH;
            if (_scrollPos < 0.0) _scrollPos = 0.0;
            if (_scrollPos > (CGFloat)_sbCount) _scrollPos = (CGFloat)_sbCount;
            [self updateSelectionMenuPosition];
            [self setNeedsDisplay];
        }
    } else if (pan.state == UIGestureRecognizerStateEnded || pan.state == UIGestureRecognizerStateCancelled) {
        if (!_useAlt && _sbCount > 0) {
            CGFloat velY = [pan velocityInView:self].y; /* points per second */
            [self startMomentumWithVelocity:velY / _cellH];
        } else {
            _scrollBarAlpha = 0.0;
            [self setNeedsDisplay];
        }
    }
}

- (void)handlePinch:(UIPinchGestureRecognizer *)pinch {
    if (pinch.state == UIGestureRecognizerStateBegan) {
        _pinchStartFontSize = _fontSize;
    } else if (pinch.state == UIGestureRecognizerStateChanged) {
        self.fontSize = _pinchStartFontSize * pinch.scale;
    } else if (pinch.state == UIGestureRecognizerStateEnded) {
        [ILXSettings shared].fontSize = _fontSize;
    }
}

@end
