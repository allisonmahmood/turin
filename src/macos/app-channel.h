#pragma once
#include <QJsonObject>

// Tells Turin.app, which started this process and reads its stdout, one thing: a JSON object on a
// line of its own (macos/app/video-host.cpp lists them). Any thread.
void tellApp(const QJsonObject &event);
