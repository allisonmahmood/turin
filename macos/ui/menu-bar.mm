/** @fileoverview menu-bar.hpp: the status item, its menu, and the small card
 *  that records a new shortcut. The menu is AppKit's own, so it
 *  looks and behaves as every menu bar menu does; the recorder is drawn in
 *  the chrome's colours. Off Cocoa (the offscreen platform, as in the
 *  checks) there is no menu bar and nothing is installed. */
#include "menu-bar.hpp"

#include "capture.hpp"
#include "chrome-theme.hpp"
#include "login-item.h"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "screen-permission.hpp"
#include "updater.h"

#include <QCoreApplication>
#include <QEvent>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QPen>
#include <QPointer>
#include <QRawFont>
#include <QScreen>
#include <QStringList>
#include <QWidget>

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <utility>

// Carbon's AssertMacros would otherwise define check() and friends.
#define __ASSERT_MACROS_DEFINE_VERSIONS_WITHOUT_UNDERSCORES 0
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

using namespace Qt::StringLiterals;

namespace {

bool onCocoa() { return QGuiApplication::platformName() == QLatin1StringView("cocoa"); }

// A shortcut in words and symbols.

/// The modifiers a chord may hold. Qt calls ⌘ Control and ⌃ Meta on macOS.
constexpr Qt::KeyboardModifiers kChordModifiers =
    Qt::MetaModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::ControlModifier;

/// `modifiers` as macOS writes them, in its order: ⌃⌥⇧⌘.
QStringList modifierSymbols(Qt::KeyboardModifiers modifiers) {
  QStringList symbols;
  if (modifiers & Qt::MetaModifier)
    symbols << QString(QChar(0x2303));
  if (modifiers & Qt::AltModifier)
    symbols << QString(QChar(0x2325));
  if (modifiers & Qt::ShiftModifier)
    symbols << QString(QChar(0x21E7));
  if (modifiers & Qt::ControlModifier)
    symbols << QString(QChar(0x2318));
  return symbols;
}

/// `hotkey` as one key cap each: its modifiers, then its key. Empty for no
/// hotkey.
QStringList keyCaps(const QKeySequence &hotkey) {
  if (hotkey.isEmpty())
    return {};
  const QKeyCombination chord = hotkey[0];
  return modifierSymbols(chord.keyboardModifiers())
         << QKeySequence(chord.key()).toString(QKeySequence::NativeText);
}

/// `hotkey` as the menu names it: ⌥⇧4.
QString shortcutText(const QKeySequence &hotkey) { return keyCaps(hotkey).join(QString()); }

/// The character a menu item takes as the key equivalent for `key`, which it
/// shows beside the title; 0 for a key a menu has no way to show.
unichar keyEquivalent(Qt::Key key) {
  if (key >= Qt::Key_F1 && key <= Qt::Key_F20)
    return unichar(NSF1FunctionKey + (key - Qt::Key_F1));
  switch (key) {
  case Qt::Key_Space:
    return ' ';
  case Qt::Key_Return:
    return NSCarriageReturnCharacter;
  case Qt::Key_Tab:
    return NSTabCharacter;
  case Qt::Key_Backspace:
    return NSBackspaceCharacter;
  case Qt::Key_Delete:
    return NSDeleteCharacter;
  case Qt::Key_Left:
    return NSLeftArrowFunctionKey;
  case Qt::Key_Right:
    return NSRightArrowFunctionKey;
  case Qt::Key_Up:
    return NSUpArrowFunctionKey;
  case Qt::Key_Down:
    return NSDownArrowFunctionKey;
  case Qt::Key_Home:
    return NSHomeFunctionKey;
  case Qt::Key_End:
    return NSEndFunctionKey;
  case Qt::Key_PageUp:
    return NSPageUpFunctionKey;
  case Qt::Key_PageDown:
    return NSPageDownFunctionKey;
  default:
    // A printable key is its own character. In lower case: a capital
    // would add ⇧ to what the menu shows.
    return key > 0x20 && key < 0x7f ? QChar(int(key)).toLower().unicode() : unichar(0);
  }
}

/// Shows `hotkey` at the right of `item`, as menus show shortcuts, or
/// nothing for none. The menu matches it only while it is open.
void showShortcut(NSMenuItem *item, const QKeySequence &hotkey) {
  const QKeyCombination chord = hotkey.isEmpty() ? QKeyCombination() : hotkey[0];
  const unichar character = hotkey.isEmpty() ? unichar(0) : keyEquivalent(chord.key());
  const Qt::KeyboardModifiers modifiers = chord.keyboardModifiers();
  NSEventModifierFlags flags = 0;
  if (modifiers & Qt::ControlModifier)
    flags |= NSEventModifierFlagCommand;
  if (modifiers & Qt::MetaModifier)
    flags |= NSEventModifierFlagControl;
  if (modifiers & Qt::AltModifier)
    flags |= NSEventModifierFlagOption;
  if (modifiers & Qt::ShiftModifier)
    flags |= NSEventModifierFlagShift;
  item.keyEquivalent = character ? [NSString stringWithCharacters:&character length:1] : @"";
  item.keyEquivalentModifierMask = character ? flags : 0;
}

// The key a press names.

struct KeyPosition {
  quint32 code;
  Qt::Key key;
};
/// The printable keys by where they sit on an ANSI keyboard. A shortcut is
/// registered by position (app-host.mm), so a press is recorded by position
/// too, not by the character it types: ⌥⇧4 types a symbol that differs by
/// layout, and names the 4 key on all of them.
constexpr std::array kAnsiKeys{
    KeyPosition{kVK_ANSI_A, Qt::Key_A},
    KeyPosition{kVK_ANSI_B, Qt::Key_B},
    KeyPosition{kVK_ANSI_C, Qt::Key_C},
    KeyPosition{kVK_ANSI_D, Qt::Key_D},
    KeyPosition{kVK_ANSI_E, Qt::Key_E},
    KeyPosition{kVK_ANSI_F, Qt::Key_F},
    KeyPosition{kVK_ANSI_G, Qt::Key_G},
    KeyPosition{kVK_ANSI_H, Qt::Key_H},
    KeyPosition{kVK_ANSI_I, Qt::Key_I},
    KeyPosition{kVK_ANSI_J, Qt::Key_J},
    KeyPosition{kVK_ANSI_K, Qt::Key_K},
    KeyPosition{kVK_ANSI_L, Qt::Key_L},
    KeyPosition{kVK_ANSI_M, Qt::Key_M},
    KeyPosition{kVK_ANSI_N, Qt::Key_N},
    KeyPosition{kVK_ANSI_O, Qt::Key_O},
    KeyPosition{kVK_ANSI_P, Qt::Key_P},
    KeyPosition{kVK_ANSI_Q, Qt::Key_Q},
    KeyPosition{kVK_ANSI_R, Qt::Key_R},
    KeyPosition{kVK_ANSI_S, Qt::Key_S},
    KeyPosition{kVK_ANSI_T, Qt::Key_T},
    KeyPosition{kVK_ANSI_U, Qt::Key_U},
    KeyPosition{kVK_ANSI_V, Qt::Key_V},
    KeyPosition{kVK_ANSI_W, Qt::Key_W},
    KeyPosition{kVK_ANSI_X, Qt::Key_X},
    KeyPosition{kVK_ANSI_Y, Qt::Key_Y},
    KeyPosition{kVK_ANSI_Z, Qt::Key_Z},
    KeyPosition{kVK_ANSI_0, Qt::Key_0},
    KeyPosition{kVK_ANSI_1, Qt::Key_1},
    KeyPosition{kVK_ANSI_2, Qt::Key_2},
    KeyPosition{kVK_ANSI_3, Qt::Key_3},
    KeyPosition{kVK_ANSI_4, Qt::Key_4},
    KeyPosition{kVK_ANSI_5, Qt::Key_5},
    KeyPosition{kVK_ANSI_6, Qt::Key_6},
    KeyPosition{kVK_ANSI_7, Qt::Key_7},
    KeyPosition{kVK_ANSI_8, Qt::Key_8},
    KeyPosition{kVK_ANSI_9, Qt::Key_9},
    KeyPosition{kVK_ANSI_Minus, Qt::Key_Minus},
    KeyPosition{kVK_ANSI_Equal, Qt::Key_Equal},
    KeyPosition{kVK_ANSI_LeftBracket, Qt::Key_BracketLeft},
    KeyPosition{kVK_ANSI_RightBracket, Qt::Key_BracketRight},
    KeyPosition{kVK_ANSI_Backslash, Qt::Key_Backslash},
    KeyPosition{kVK_ANSI_Semicolon, Qt::Key_Semicolon},
    KeyPosition{kVK_ANSI_Quote, Qt::Key_Apostrophe},
    KeyPosition{kVK_ANSI_Comma, Qt::Key_Comma},
    KeyPosition{kVK_ANSI_Period, Qt::Key_Period},
    KeyPosition{kVK_ANSI_Slash, Qt::Key_Slash},
    KeyPosition{kVK_ANSI_Grave, Qt::Key_QuoteLeft},
};

/// The key `event` is a press of: by position for a printable key, else as
/// Qt names it (the function keys, the arrows, Space, Return).
Qt::Key pressedKey(const QKeyEvent &event) {
  const Qt::Key named = Qt::Key(event.key());
  // A key that types nothing is what Qt calls it. Its position is not
  // asked: an event made without one says 0, which is the A key's. A dead
  // key (⌥E) does type, once the next key is pressed.
  const bool dead = named >= Qt::Key_Dead_Grave && named <= Qt::Key_Dead_Longsolidusoverlay;
  if (named >= Qt::Key_Escape && !dead)
    return named;
  const auto found = std::ranges::find(kAnsiKeys, event.nativeVirtualKey(), &KeyPosition::code);
  return found != kAnsiKeys.end() ? found->key : named;
}

/// Whether `event`, a press of `key`, came from the numeric keypad. Its
/// keys are named as the main keyboard's are (the 4 there is Qt::Key_4 too)
/// and sit at positions a shortcut is not registered by, so one recorded
/// from the keypad would answer to the main keyboard's key instead. Qt marks
/// the arrow keys as the keypad's as well on macOS; those are their own.
bool onKeypad(const QKeyEvent &event, Qt::Key key) {
  const bool arrow =
      key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up || key == Qt::Key_Down;
  return (event.modifiers() & Qt::KeypadModifier) && !arrow;
}

/// The modifier `key` is, or none.
Qt::KeyboardModifier modifierOf(Qt::Key key) {
  switch (key) {
  case Qt::Key_Shift:
    return Qt::ShiftModifier;
  case Qt::Key_Control:
    return Qt::ControlModifier;
  case Qt::Key_Meta:
    return Qt::MetaModifier;
  case Qt::Key_Alt:
  case Qt::Key_AltGr:
    return Qt::AltModifier;
  default:
    return Qt::NoModifier;
  }
}

/// Inter Display where it has every character of `text` itself, else the
/// system's font: a key cap's symbol must not come from whichever face Qt's
/// font merging happens on.
QFont keyCapFont(const QString &text, int pixelSize) {
  QFont inter(annotationTextFontName(TextFont::InterDisplay));
  inter.setWeight(QFont::DemiBold);
  inter.setPixelSize(pixelSize);
  const QRawFont face = QRawFont::fromFont(inter);
  const auto inFace = [&face](QChar character) { return face.supportsCharacter(character); };
  if (face.isValid() && std::ranges::all_of(text, inFace))
    return inter;
  QFont system = QFontDatabase::systemFont(QFontDatabase::GeneralFont);
  system.setWeight(QFont::DemiBold);
  system.setPixelSize(pixelSize);
  return system;
}

/// The card on which the user presses a new shortcut. A chord is a
/// key with ⌘, ⌥ or ⌃, or a function key alone, and never a key of the
/// numeric keypad; Esc leaves the shortcut as it is and ⌫ removes it. Closes
/// once `choose` takes a chord, and when the user turns to something else.
/// GUI thread.
class ShortcutRecorder final : public QWidget {
public:
  /// `choose` is asked to take each chord pressed; false keeps the card up,
  /// saying the chord cannot be had.
  ShortcutRecorder(const QKeySequence &current, std::function<bool(const QKeySequence &)> choose)
      : current_(current), choose_(std::move(choose)) {
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                   Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose);
    setAttribute(Qt::WA_QuitOnClose, false);
    setFocusPolicy(Qt::StrongFocus);
    setWindowTitle(u"Shortcut"_s);
    setFixedSize(kCard + QSize(2 * kShadow, 2 * kShadow));
  }

  /// Puts the card under `anchor`, centred on it; in the middle of the main
  /// screen without one, or with one on no screen (a status item the menu
  /// bar has no room for is laid out nowhere). Wholly inside the work area
  /// either way: macOS moves a window that reaches up behind the menu bar.
  void place(const std::optional<QPoint> &anchor) {
    QScreen *anchored = anchor ? QGuiApplication::screenAt(*anchor) : nullptr;
    QScreen *screen = anchored ? anchored : QGuiApplication::primaryScreen();
    if (!screen)
      return;
    const QRect available = screen->availableGeometry();
    const QPoint corner = anchored ? QPoint(anchor->x() - width() / 2, anchor->y() + 6 - kShadow)
                                   : available.center() - QPoint(width() / 2, height() / 2);
    move(std::clamp(corner.x(), available.left(),
                    std::max(available.left(), available.right() + 1 - width())),
         std::clamp(corner.y(), available.top(),
                    std::max(available.top(), available.bottom() + 1 - height())));
  }

protected:
  bool event(QEvent *event) override {
    // Another window, or another app, has the keys now.
    if (event->type() == QEvent::WindowDeactivate)
      close();
    return QWidget::event(event);
  }

  void keyPressEvent(QKeyEvent *event) override {
    const Qt::Key key = pressedKey(*event);
    const Qt::KeyboardModifiers modifiers = event->modifiers() & kChordModifiers;
    if (const Qt::KeyboardModifier modifier = modifierOf(key)) {
      held_ = modifiers | modifier;
      refused_ = {};
      message_.clear();
      update();
      return;
    }
    if (event->isAutoRepeat())
      return;
    if (modifiers == Qt::NoModifier && key == Qt::Key_Escape) {
      close();
      return;
    }
    if (modifiers == Qt::NoModifier && (key == Qt::Key_Backspace || key == Qt::Key_Delete)) {
      choose({});
      return;
    }
    const QKeySequence chord(QKeyCombination(modifiers, key));
    // Said before a missing modifier is: adding one would not help.
    if (onKeypad(*event, key)) {
      refuse(chord, u"Use the number row, not the keypad"_s);
      return;
    }
    // What app-host.mm can register: anything else would take ordinary
    // typing from every app.
    const bool function = key >= Qt::Key_F1 && key <= Qt::Key_F20;
    if (!function && !(modifiers & ~Qt::KeyboardModifiers(Qt::ShiftModifier))) {
      refuse(chord, u"Hold %1, %2 or %3 with a key"_s.arg(QChar(0x2318), QChar(0x2325),
                                                             QChar(0x2303)));
      return;
    }
    choose(chord);
  }

  void keyReleaseEvent(QKeyEvent *event) override {
    if (const Qt::KeyboardModifier modifier = modifierOf(Qt::Key(event->key()))) {
      held_ = (event->modifiers() & kChordModifiers) & ~Qt::KeyboardModifiers(modifier);
      update();
    }
  }

  void paintEvent(QPaintEvent *) override {
    const ChromeTheme &theme = chromeTheme();
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF card = QRectF(rect()).adjusted(kShadow, kShadow, -kShadow, -kShadow);
    drawChromePanel(painter, card, theme, kRadius);

    QFont title(annotationTextFontName(TextFont::InterDisplay));
    title.setWeight(QFont::DemiBold);
    title.setPixelSize(16);
    painter.setFont(title);
    painter.setPen(theme.foreground);
    painter.drawText(QRectF(card.left(), card.top() + 20, card.width(), 22), Qt::AlignCenter,
                     u"Press a new shortcut"_s);

    // The chord: what is held, else what was refused, else what is set.
    const bool refused = !refused_.isEmpty() && held_ == Qt::NoModifier;
    const QStringList caps = held_ != Qt::NoModifier ? modifierSymbols(held_)
                             : refused               ? keyCaps(refused_)
                                                     : keyCaps(current_);
    const QRectF row(card.left(), card.top() + 60, card.width(), kCap);
    if (caps.isEmpty()) {
      painter.setFont(chromeFont(13));
      painter.setPen(theme.muted);
      painter.drawText(row, Qt::AlignCenter, u"No shortcut"_s);
    } else {
      paintCaps(painter, row, caps, kCap, 17,
                held_ != Qt::NoModifier ? QPen(theme.accent, 1.5)
                : refused               ? QPen(theme.warning, 1.5)
                                        : QPen(theme.buttonBorder.brush(row), 1));
    }

    painter.setFont(chromeFont(12));
    painter.setPen(theme.warning);
    painter.drawText(QRectF(card.left() + 16, row.bottom() + 10, card.width() - 32, 18),
                     Qt::AlignCenter, message_);

    // What the two keys that are not shortcuts do.
    const QFont words = chromeFont(11);
    const QFontMetricsF metrics(words);
    const QString cancel = u"Cancel"_s;
    const QString remove = u"Remove"_s;
    const QString escape = u"esc"_s;
    const QString backspace(QChar(0x232B));
    const auto capWidth = [](const QString &cap) {
      return std::max<qreal>(kHintCap + 4,
                             QFontMetricsF(keyCapFont(cap, 11)).horizontalAdvance(cap) + 12);
    };
    const qreal total = capWidth(escape) + 6 + metrics.horizontalAdvance(cancel) + 18 +
                        capWidth(backspace) + 6 + metrics.horizontalAdvance(remove);
    qreal x = card.center().x() - total / 2.0;
    const qreal y = card.bottom() - 18 - kHintCap;
    for (const auto &[cap, word] : {std::pair{escape, cancel}, std::pair{backspace, remove}}) {
      const QRectF key(x, y, capWidth(cap), kHintCap);
      paintCaps(painter, key, {cap}, kHintCap, 11, QPen(theme.buttonBorder.brush(key), 1));
      x = key.right() + 6;
      painter.setFont(words);
      painter.setPen(theme.muted);
      const qreal width = metrics.horizontalAdvance(word);
      painter.drawText(QRectF(x, y, width + 1, kHintCap), Qt::AlignLeft | Qt::AlignVCenter, word);
      x += width + 18;
    }
  }

private:
  /// Draws `caps` as key caps `height` tall, side by side and centred in
  /// `row`, outlined with `outline`.
  static void paintCaps(QPainter &painter, const QRectF &row, const QStringList &caps,
                        qreal height, int pixelSize, const QPen &outline) {
    const ChromeTheme &theme = chromeTheme();
    constexpr qreal gap = 6;
    QList<qreal> widths;
    qreal total = -gap;
    for (const QString &cap : caps) {
      const qreal width = std::max(
          height + 4, QFontMetricsF(keyCapFont(cap, pixelSize)).horizontalAdvance(cap) +
                          (pixelSize > 12 ? 22 : 12));
      widths << width;
      total += width + gap;
    }
    qreal x = row.center().x() - total / 2.0;
    for (qsizetype index = 0; index < caps.size(); ++index) {
      const QRectF cap(x, row.center().y() - height / 2.0, widths[index], height);
      painter.setPen(outline);
      painter.setBrush(theme.buttonHover);
      painter.drawRoundedRect(cap.adjusted(0.5, 0.5, -0.5, -0.5), height / 4.5, height / 4.5);
      painter.setFont(keyCapFont(caps[index], pixelSize));
      painter.setPen(theme.foreground);
      painter.drawText(cap, Qt::AlignCenter, caps[index]);
      x += widths[index] + gap;
    }
  }

  void choose(const QKeySequence &chord) {
    if (choose_ && choose_(chord)) {
      close();
      return;
    }
    refuse(chord, u"%1 is not available. Try another."_s.arg(shortcutText(chord)));
  }

  void refuse(const QKeySequence &chord, const QString &message) {
    refused_ = chord;
    message_ = message;
    held_ = Qt::NoModifier;
    update();
  }

  static constexpr QSize kCard{296, 182};
  /// Room around the card, inside the window, for the shadow it paints.
  static constexpr int kShadow = 16;
  static constexpr qreal kRadius = 14;
  static constexpr qreal kCap = 40;
  static constexpr qreal kHintCap = 20;

  QKeySequence current_;
  std::function<bool(const QKeySequence &)> choose_;
  /// The modifiers down now, shown as they are pressed.
  Qt::KeyboardModifiers held_;
  /// The last chord that could not be had, and why.
  QKeySequence refused_;
  QString message_;
};

/// Draws the status item's picture in `bounds`: a viewfinder's four
/// corners around a point.
void drawStatusGlyph(NSRect bounds) {
  constexpr CGFloat inset = 2.75;
  constexpr CGFloat arm = 4.5;
  constexpr CGFloat radius = 1.25;
  constexpr CGFloat point = 2.5;
  const NSRect frame = NSInsetRect(bounds, inset, inset);
  NSBezierPath *corners = [NSBezierPath bezierPath];
  corners.lineWidth = 2;
  corners.lineCapStyle = NSLineCapStyleRound;
  corners.lineJoinStyle = NSLineJoinStyleRound;
  for (const CGFloat towardX : {1.0, -1.0}) {
    for (const CGFloat towardY : {1.0, -1.0}) {
      const NSPoint corner = NSMakePoint(towardX > 0 ? NSMinX(frame) : NSMaxX(frame),
                                         towardY > 0 ? NSMinY(frame) : NSMaxY(frame));
      const NSPoint end = NSMakePoint(corner.x, corner.y + towardY * arm);
      [corners moveToPoint:NSMakePoint(corner.x + towardX * arm, corner.y)];
      [corners appendBezierPathWithArcFromPoint:corner toPoint:end radius:radius];
      [corners lineToPoint:end];
    }
  }
  [NSColor.blackColor set];
  [corners stroke];
  [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(NSMidX(bounds) - point,
                                                     NSMidY(bounds) - point, 2 * point,
                                                     2 * point)] fill];
}

/// The status item's picture, drawn at whatever scale the menu bar asks
/// for. A template, so the menu bar tints it for its own light or dark.
NSImage *statusImage() {
  NSImage *image = [NSImage imageWithSize:NSMakeSize(18, 18)
                                  flipped:NO
                           drawingHandler:^BOOL(NSRect bounds) {
                             drawStatusGlyph(bounds);
                             return YES;
                           }];
  // Not image.template: that is a C++ keyword.
  [image setTemplate:YES];
  image.accessibilityDescription = @"Turin";
  return image;
}

/// The same while a recording runs: a red dot in a ring, in colour, as the
/// menu bar's own recording items are.
NSImage *recordingImage() {
  NSImage *image = [NSImage
      imageWithSize:NSMakeSize(18, 18)
            flipped:NO
     drawingHandler:^BOOL(NSRect bounds) {
       [NSColor.systemRedColor set];
       NSBezierPath *ring = [NSBezierPath bezierPathWithOvalInRect:NSInsetRect(bounds, 2.5, 2.5)];
       ring.lineWidth = 1.75;
       [ring stroke];
       [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(bounds, 5.5, 5.5)] fill];
       return YES;
     }];
  image.accessibilityDescription = @"Turin, recording";
  return image;
}

/// The pictures and videos Turin opens (Info.plist lists the same), for the
/// open panel. UTType is found by name: the app does not link its framework.
NSArray *documentTypes() {
  const Class type = NSClassFromString(@"UTType");
  NSMutableArray *types = [NSMutableArray array];
  for (NSString *identifier in @[
         @"public.png", @"public.jpeg", @"public.heic", @"public.tiff", @"org.webmproject.webp",
         @"com.microsoft.bmp", @"com.compuserve.gif", @"public.mpeg-4",
         @"com.apple.quicktime-movie", @"com.apple.m4v-video"
       ]) {
    if (id found = [type typeWithIdentifier:identifier])
      [types addObject:found];
  }
  // macOS has no types of its own for these: whichever app's it goes by.
  for (NSString *extension in @[ @"mkv", @"webm" ]) {
    if (id found = [type typeWithFilenameExtension:extension])
      [types addObject:found];
  }
  return types;
}

} // namespace

/// The status item and its menu. GUI thread.
@interface TurinMenuBar : NSObject <NSMenuDelegate>
@property(nonatomic, readonly, strong) TurinLoginItem *login;
- (instancetype)initWithActions:(MenuBarActions)actions
                        capture:(QKeySequence)capture
                         record:(QKeySequence)record;
- (void)showRecording:(BOOL)recording;
/// Takes the item off the menu bar and closes what it opened, for good.
- (void)remove;
@end

@implementation TurinMenuBar {
  MenuBarActions _actions;
  QKeySequence _captureKey;
  QKeySequence _recordKey;
  BOOL _recording;
  NSStatusItem *_item;
  NSMenuItem *_capture;
  NSMenuItem *_record;
  NSMenuItem *_captureShortcut;
  NSMenuItem *_recordShortcut;
  NSMenuItem *_wholeWindows;
  NSMenuItem *_permission;
  NSOpenPanel *_openPanel;
  TurinUpdater *_updater;
  QPointer<ShortcutRecorder> _recorder;
}

- (instancetype)initWithActions:(MenuBarActions)actions
                        capture:(QKeySequence)capture
                         record:(QKeySequence)record {
  if ((self = [super init])) {
    _actions = std::move(actions);
    _captureKey = std::move(capture);
    _recordKey = std::move(record);
    _item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    _item.button.image = statusImage();
    _item.button.toolTip = @"Turin";

    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Turin"];
    menu.delegate = self;
    _capture = [self add:@"Capture Screenshot" action:@selector(capture:) to:menu];
    _record = [self add:@"" action:@selector(record:) to:menu];
    [self add:@"Edit Clipboard Image" action:@selector(editClipboard:) to:menu];
    [self add:@"Open Image or Video…" action:@selector(openDocument:) to:menu];
    [menu addItem:NSMenuItem.separatorItem];
    _wholeWindows = [self add:@"Capture Windows Whole, Even When Covered"
                       action:@selector(toggleWholeWindows:)
                           to:menu];
    _captureShortcut = [self add:@"" action:@selector(changeShortcut:) to:menu];
    _recordShortcut = [self add:@"" action:@selector(changeShortcut:) to:menu];
    _permission = [self add:@"" action:@selector(openOnboarding:) to:menu];
    if ([NSBundle.mainBundle objectForInfoDictionaryKey:@"SUPublicEDKey"]) {
      _login = [TurinLoginItem installedItem];
      if (_login)
        [menu addItem:_login];
      __weak TurinMenuBar *weakSelf = self;
      _updater = [[TurinUpdater alloc] initWithMenu:menu
                                         canRestart:^BOOL {
                                           TurinMenuBar *bar = weakSelf;
                                           return bar && bar->_item && !bar->_login.offer &&
                                                  !NSApp.modalWindow && !bar->_openPanel &&
                                                  bar->_actions.canRestart();
                                         }
                                      setRestarting:_actions.setRestarting];
    }
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *quit = [self add:@"Quit Turin" action:@selector(quit:) to:menu];
    quit.keyEquivalent = @"q";
    quit.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    [self refresh];
    _item.menu = menu;
  }
  return self;
}

- (NSMenuItem *)add:(NSString *)title action:(SEL)action to:(NSMenu *)menu {
  NSMenuItem *item = [menu addItemWithTitle:title action:action keyEquivalent:@""];
  item.target = self;
  return item;
}

- (void)refresh {
  [_login refresh];
  showShortcut(_capture, _captureKey);
  showShortcut(_record, _recordKey);
  _record.title = _recording ? @"Stop Recording" : @"Record Screen";
  const auto title = [](const QString &what, const QKeySequence &key) {
    return (key.isEmpty() ? u"%1 Shortcut: None (Set…)"_s.arg(what)
                          : u"%1 Shortcut: %2 (Change…)"_s.arg(what, shortcutText(key)))
        .toNSString();
  };
  _captureShortcut.title = title(u"Screenshot"_s, _captureKey);
  _recordShortcut.title = title(u"Recording"_s, _recordKey);
  _wholeWindows.state = loadWholeWindows(defaultConfigPath()) ? NSControlStateValueOn
                                                              : NSControlStateValueOff;
  _permission.title = hasScreenCapturePermission() ? @"Screen Recording: Granted"
                                                   : @"Screen Recording: Setup Required…";
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
  static_cast<void>(menu);
  [self refresh];
}

/// Runs one of the app's actions once AppKit is done with the menu: what it
/// starts (the picker, an editor) may run a while.
- (void)run:(std::function<void()> MenuBarActions::*)action {
  __weak TurinMenuBar *weakSelf = self;
  QMetaObject::invokeMethod(
      qApp,
      [weakSelf, action] {
        TurinMenuBar *menuBar = weakSelf;
        if (menuBar && menuBar->_item && menuBar->_actions.*action)
          (menuBar->_actions.*action)();
      },
      Qt::QueuedConnection);
}

- (void)capture:(id)sender {
  static_cast<void>(sender);
  [self run:&MenuBarActions::onCapture];
}

- (void)record:(id)sender {
  static_cast<void>(sender);
  [self run:&MenuBarActions::onRecord];
}

- (void)showRecording:(BOOL)recording {
  _recording = recording;
  _item.button.image = recording ? recordingImage() : statusImage();
  [self refresh];
}

- (void)toggleWholeWindows:(id)sender {
  static_cast<void>(sender);
  saveWholeWindows(defaultConfigPath(), !loadWholeWindows(defaultConfigPath()));
}

- (void)editClipboard:(id)sender {
  static_cast<void>(sender);
  [self run:&MenuBarActions::onEditClipboard];
}

- (void)openOnboarding:(id)sender {
  static_cast<void>(sender);
  [self run:&MenuBarActions::onOpenOnboarding];
}

- (void)quit:(id)sender {
  static_cast<void>(sender);
  [self run:&MenuBarActions::onQuit];
}

- (void)openDocument:(id)sender {
  static_cast<void>(sender);
  // An accessory app's panel opens behind the app in front otherwise.
  [NSApp activate];
  if (_openPanel) {
    [_openPanel makeKeyAndOrderFront:nil];
    return;
  }
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = YES;
  panel.canChooseDirectories = NO;
  panel.allowsMultipleSelection = NO;
  panel.allowedContentTypes = documentTypes();
  _openPanel = panel;
  __weak TurinMenuBar *weakSelf = self;
  [panel beginWithCompletionHandler:^(NSModalResponse response) {
    TurinMenuBar *menuBar = weakSelf;
    if (!menuBar)
      return;
    menuBar->_openPanel = nil;
    NSString *chosen = response == NSModalResponseOK ? panel.URL.path : nil;
    if (!chosen || !menuBar->_item || !menuBar->_actions.onOpenFile)
      return;
    // Once the panel is gone: the editor it opens takes the screen.
    QMetaObject::invokeMethod(
        qApp,
        [weakSelf, path = QString::fromNSString(chosen)] {
          TurinMenuBar *live = weakSelf;
          if (live && live->_item && live->_actions.onOpenFile)
            live->_actions.onOpenFile(path);
        },
        Qt::QueuedConnection);
  }];
}

- (void)changeShortcut:(id)sender {
  const Hotkey which = sender == _recordShortcut ? Hotkey::Record : Hotkey::Capture;
  if (!_recorder) {
    __weak TurinMenuBar *weakSelf = self;
    const QKeySequence &current = which == Hotkey::Record ? _recordKey : _captureKey;
    _recorder = new ShortcutRecorder(current, [weakSelf, which](const QKeySequence &chosen) {
      TurinMenuBar *menuBar = weakSelf;
      if (!menuBar || !menuBar->_actions.onHotkeyChanged ||
          !menuBar->_actions.onHotkeyChanged(which, chosen))
        return false;
      (which == Hotkey::Record ? menuBar->_recordKey : menuBar->_captureKey) = chosen;
      [menuBar refresh];
      return true;
    });
    // Under the status item, like the menu it came from.
    std::optional<QPoint> anchor;
    if (NSWindow *window = _item.button.window; window && NSScreen.screens.count > 0) {
      // AppKit measures up from the main screen's bottom, Qt down from its top.
      const NSRect frame = window.frame;
      anchor = QPoint(qRound(NSMidX(frame)),
                      qRound(NSMaxY(NSScreen.screens.firstObject.frame) - NSMinY(frame)));
    }
    _recorder->place(anchor);
  }
  // The keys go to the active app's key window.
  [NSApp activate];
  _recorder->show();
  _recorder->raise();
  _recorder->activateWindow();
}

- (void)remove {
  _updater = nil;
  [_login dismissOffer];
  if (_recorder)
    delete _recorder.data();
  [_openPanel cancel:nil];
  _openPanel = nil;
  if (_item)
    [NSStatusBar.systemStatusBar removeStatusItem:_item];
  _item = nil;
  _actions = {};
}
@end

namespace {

/// The one menu bar item, while the application runs.
TurinMenuBar *installed = nil;

void removeMenuBar() {
  [installed remove];
  installed = nil;
}

} // namespace

void dismissLoginOffer() { [installed.login dismissOffer]; }

void showRecording(bool recording) { [installed showRecording:recording]; }

void installMenuBar(MenuBarActions actions, const QKeySequence &capture,
                    const QKeySequence &record) {
  if (!onCocoa() || installed)
    return;
  installed = [[TurinMenuBar alloc] initWithActions:std::move(actions)
                                            capture:capture
                                             record:record];
  // Gone before the app's actions are: with the event loop, or, for an
  // application that never ran one, as the application goes.
  QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp, removeMenuBar);
  qAddPostRoutine(removeMenuBar);
}
