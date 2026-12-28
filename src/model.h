#pragma once
#include <QJsonObject>
#include <QRectF>
#include <QUuid>
#include <QVector>
struct Span {
    double start = 0, end = 0;
    QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
};
struct Zoom {
    double start = 0, end = 0, x = .5, y = .5, amount = 1.8;
    QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
};
struct Edit {
    double duration = 0;
    QVector<Span> spans;
    QVector<Zoom> zooms;
    QRectF crop{0, 0, 1, 1};
    double padding = .07, corners = .015, shadow = .45, cameraSize = .18, cameraX = .79,
           cameraY = .75, cameraCorners = .12, cameraShadow = .45;
    // How much the camera's background is blurred behind the person; 0 leaves it alone.
    double cameraBlur = 0;
    QString cameraShape = "rectangle";
    QString windowTransparency = "off";
    double windowOpacity = .96;
    bool camera = true, mic = true, desktop = true;
    QString background, color = "#182638";
    // How round the recorded window's own corners are, as a share of the recording's width: the
    // frame is never less so, as there is no window outside them. 0 for an area of the screen.
    double sourceCorner = 0;
    double length() const;
    double sourceTime(double edited) const;
    double editedTime(double source) const;
    double zoomAt(double source, double &x, double &y) const;
    void remove(double start, double end);
    bool split(double at);
    QVector<Span> runs() const;
    QJsonObject json() const;
    static Edit fromJson(const QJsonObject &o);
};
