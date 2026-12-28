#pragma once
#include <QJsonObject>
#include <QRect>
#include <QString>
#include <optional>

// What the capture overlay's record mode hands to the video process: which monitor, which
// part of it, and the audio and camera choices. Coordinates are logical pixels: Hyprland's, or
// macOS's points.
struct RecordRequest {
    QString monitor;      // the monitor's name, e.g. "DP-3"
    QRect monitorLogical; // the monitor in global logical coordinates
    double scale = 1;     // the monitor's scale; native pixels = logical * scale
    int transform = 0;    // Hyprland transform, 0-7
    QRect area;           // the picked area, logical, relative to the monitor's top-left
    QString mic;          // QAudioDevice id; empty records no microphone
    QString camera;       // QCameraDevice id; empty records no camera
    bool desktopAudio = false;
    // macOS only, 0 elsewhere. There the devices are AVCaptureDevice unique ids.
    quint32 display = 0; // CGDirectDisplayID: two monitors of one model share a name
    // CGWindowID of a picked window, which is then recorded wherever it goes and whatever covers
    // it. `area` is where it was, and desktop audio is what its app plays. 0 records the area.
    quint32 window = 0;

    // The picked area in the monitor's native pixels, as the screen stream delivers them.
    QRect nativeArea() const;
    // The monitor's size in native pixels.
    QSize nativeSize() const;
    // Why Turin can't record this yet; empty when it can.
    QString unsupported() const;
    QJsonObject toJson() const;
    static std::optional<RecordRequest> fromJson(const QJsonObject &json);
};
