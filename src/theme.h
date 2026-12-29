#pragma once
#include "chrome-theme.hpp"
#include <QColor>
#include <QFont>
#include <QObject>
#include <functional>

// Where the palette that follows the desktop's appearance is: Omarchy's theme, or on macOS the one
// Turin.app keeps in step with light and dark (macos/ui/theme-bridge.mm).
QString systemThemeDirectory();
// Whether that is a dark one, until its file has been read.
bool systemThemeDark();

// The same palette as the screenshot editor supplies the colours and
// fonts for Turin's video UI. QML reads it as the `theme` context property; painted
// chrome items (src/chrome-items.h) read the full ChromeTheme, gradient borders included.
// $OMACAP_THEME_ROOT replaces ~/.local/state/omarchy/current, for tests.
class Theme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QColor surface READ surface NOTIFY changed)
    Q_PROPERTY(QColor foreground READ foreground NOTIFY changed)
    Q_PROPERTY(QColor scrim READ scrim NOTIFY changed)
    Q_PROPERTY(QColor muted READ muted NOTIFY changed)
    Q_PROPERTY(QColor accent READ accent NOTIFY changed)
    Q_PROPERTY(QColor accentText READ accentText NOTIFY changed)
    Q_PROPERTY(QColor primary READ primary NOTIFY changed)
    Q_PROPERTY(QColor primaryText READ primaryText NOTIFY changed)
    Q_PROPERTY(QColor tool READ tool NOTIFY changed)
    Q_PROPERTY(QColor toolText READ toolText NOTIFY changed)
    Q_PROPERTY(QColor shadow READ shadow NOTIFY changed)
    Q_PROPERTY(QColor onScrim READ onScrim NOTIFY changed)
    Q_PROPERTY(int outline READ outline NOTIFY changed)
    Q_PROPERTY(int shadowOffset READ shadowOffset NOTIFY changed)
    Q_PROPERTY(QColor warning READ warning NOTIFY changed)
    Q_PROPERTY(QColor button READ button NOTIFY changed)
    Q_PROPERTY(QColor buttonHover READ buttonHover NOTIFY changed)
    Q_PROPERTY(QColor buttonSelected READ buttonSelected NOTIFY changed)
    Q_PROPERTY(QColor buttonText READ buttonText NOTIFY changed)
    Q_PROPERTY(QColor buttonHoverText READ buttonHoverText NOTIFY changed)
    Q_PROPERTY(QColor buttonSelectedText READ buttonSelectedText NOTIFY changed)
    Q_PROPERTY(QColor tooltipBackground READ tooltipBackground NOTIFY changed)
    Q_PROPERTY(QColor tooltipText READ tooltipText NOTIFY changed)
    Q_PROPERTY(QColor tooltipBorder READ tooltipBorder NOTIFY changed)
    Q_PROPERTY(QColor toastBackground READ toastBackground NOTIFY changed)
    Q_PROPERTY(QColor toastText READ toastText NOTIFY changed)
  public:
    explicit Theme(QObject *parent = nullptr);
    const ChromeTheme &chrome() const { return watcher.theme(); }
    QColor surface() const { return chrome().surface; }
    QColor foreground() const { return chrome().foreground; }
    QColor scrim() const { return chrome().scrim; }
    QColor muted() const { return chrome().muted; }
    QColor accent() const { return chrome().accent; }
    QColor accentText() const { return chrome().accentText; }
    QColor primary() const { return chrome().primary; }
    QColor primaryText() const { return chrome().primaryText; }
    QColor tool() const { return chrome().tool; }
    QColor toolText() const { return chrome().toolText; }
    QColor shadow() const { return chrome().shadow; }
    QColor onScrim() const { return chrome().onScrim; }
    int outline() const { return chrome().outline; }
    int shadowOffset() const { return chrome().shadowOffset; }
    QColor warning() const { return chrome().warning; }
    QColor button() const { return chrome().button; }
    QColor buttonHover() const { return chrome().buttonHover; }
    QColor buttonSelected() const { return chrome().buttonSelected; }
    QColor buttonText() const { return chrome().buttonText; }
    QColor buttonHoverText() const { return chrome().buttonHoverText; }
    QColor buttonSelectedText() const { return chrome().buttonSelectedText; }
    QColor tooltipBackground() const { return chrome().tooltipBackground; }
    QColor tooltipText() const { return chrome().tooltipText; }
    QColor tooltipBorder() const { return chrome().tooltipBorder; }
    QColor toastBackground() const { return chrome().toastBackground; }
    QColor toastText() const { return chrome().toastText; }
    // The desktop's wallpaper, the default video background.
    QString wallpaper() const { return wallpaperFinder()(); }
    // The same, to be asked on any thread and after this has gone.
    std::function<QString()> wallpaperFinder() const;
    // Omasnap's chrome faces: Adwaita Sans (Noto Sans fallback), and monospace for readouts.
    Q_INVOKABLE QFont font(int pixelSize, bool bold = false) const;
    Q_INVOKABLE QFont mono(int pixelSize, bool bold = false) const;
    // `color` with its alpha scaled by alpha/255, as Omasnap's chromeAlpha.
    Q_INVOKABLE QColor alpha(const QColor &color, int alpha) const;
    // Key names as this platform writes them: "Ctrl+Z" is ⌘Z on a Mac.
    Q_INVOKABLE QString keys(const QString &text) const;
  signals:
    void changed();

  private:
    QString root;
    ChromeThemeWatcher watcher;
};
