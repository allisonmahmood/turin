/** @fileoverview Resolves local image targets accepted by the command line. */
#pragma once

#include <QString>
#include <QStringList>

/** Returns an existing local path for a raw path or local file URL. */
QString resolveLocalImagePath(const QString &target);

class QCommandLineParser;
/** Shared by the pre-QApplication shell choice and normal CLI validation. */
void configureCaptureCommandLine(QCommandLineParser &parser, bool beforeQt = false);
/** Whether `arguments`, as `parsed`, mean the same once QApplication has taken
 *  its own options off them. It would take -reverse even where that reads as
 *  the value of --file, so everything with a dash has to be an option here. */
[[nodiscard]] bool readsTheSameAfterQt(const QCommandLineParser &parsed,
                                       const QStringList &arguments);
bool windowedEditorRequested(const QCommandLineParser &parser, bool defaultWindow);
