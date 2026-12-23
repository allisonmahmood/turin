/** @fileoverview Asking Hyprland what hyprctl asks, without starting it. */
#pragma once

#include <QByteArray>
#include <QStringList>

#include <optional>

/// What `hyprctl <arguments>` prints: a flag such as -j, --batch or none, then
/// the request. Asked over Hyprland's own socket, which takes a fraction of a
/// millisecond where a hyprctl process takes three. None when Hyprland did not
/// answer within `timeoutMs`. Blocks the calling thread until then.
///
/// Without $HYPRLAND_INSTANCE_SIGNATURE, hyprctl itself is run: the tests put
/// their own on $PATH.
[[nodiscard]] std::optional<QByteArray> hyprctl(const QStringList &arguments,
                                                int timeoutMs = 500);
