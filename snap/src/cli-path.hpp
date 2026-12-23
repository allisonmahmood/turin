/** @fileoverview Resolves local image targets accepted by the command line. */
#pragma once

#include <QString>
#include <QStringList>

/** Returns an existing local path for a raw path or local file URL. */
QString resolveLocalImagePath(const QString &target);

class QCommandLineParser;
/** Shared by the pre-QApplication shell choice and normal CLI validation. */
void configureCaptureCommandLine(QCommandLineParser &parser, bool beforeQt = false);
/** Whether QApplication would take something off this command line, even what
 *  looks like the value of an option: only Qt then knows what is left. */
[[nodiscard]] bool mentionsQtOption(const QStringList &arguments);
bool windowedEditorRequested(const QCommandLineParser &parser, bool defaultWindow);
