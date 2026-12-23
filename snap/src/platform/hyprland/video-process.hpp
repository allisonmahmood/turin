/** @fileoverview turin-video, the program that records and edits video. */
#pragma once

#include <QString>

/// Where turin-video is: beside this program in a build, or under lib/turin
/// next to its bin once installed. Empty when it is missing.
[[nodiscard]] QString videoProgram();
/// Replaces this process with turin-video, given the same arguments. Returns
/// only when it cannot: the exit code.
int becomeVideoProcess(char **argv);
