#pragma once
#include "record-request.h"
#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QRect>
#include <QSize>
#include <QString>
#include <optional>

// Where the recording chrome may go. Once a recording starts, nothing Turin paints may land
// in the encoded area, so the HUD and outline stay outside a guard around it: beside the area
// on its monitor, else on another monitor, else nowhere. The countdown is centred on the area;
// it is gone before the first kept frame (see Recorder). macOS leaves Turin's windows out of what
// it captures, so there the HUD may cover the area rather than go to another monitor.

struct Monitor {
    QString name;
    QRect logical; // global logical coordinates
};

struct RecordingLayout {
    QRect encoded;            // the encoded area in the monitor's native pixels, even-sized
    QRect guard;              // global logical; contains every encoded pixel, plus a margin
    QRect countdown;          // global logical
    std::optional<QRect> hud; // global logical
    QString hudMonitor;
    QList<QRect> outline; // global logical strips around the guard
};

// The picked area in native pixels, shrunk to even sides and kept inside the monitor.
QRect encodedArea(const RecordRequest &request);

// Places the chrome for `request`. `monitors` lists every monitor, including the recorded one.
// `mayCover`: nothing of Turin's is ever captured, so the HUD may go over the area. A recorded
// window gets no outline, which would stay behind when it moves.
RecordingLayout layoutRecording(const RecordRequest &request, const QList<Monitor> &monitors,
                                QSize hudSize, QSize countdownSize, bool mayCover = false);

// The recorded monitor in `hyprctl -j monitors` output, as the capture worker watches it
// (--display): its mode, scale, transform, position and mirroring. Nothing when it is gone or no
// longer as `request` describes it, i.e. the display changed after the area was picked, and the
// chrome and crop would be placed wrongly.
std::optional<QJsonObject> requestedDisplay(const RecordRequest &request,
                                            const QByteArray &monitorsJson);

// The key that runs `turin --record`, from `hyprctl binds -j`, e.g. "Super + Alt + R".
// Binds made in Lua configs only expose their description, so one naming Turin and
// recording counts too. Empty when there is none.
QString recordHotkey(const QByteArray &bindsJson);
