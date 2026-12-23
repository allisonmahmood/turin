/** @fileoverview Splits one image operation over every core. */
#pragma once

#include <QList>
#include <QtConcurrent/QtConcurrentMap>

#include <numeric>

/// Runs `work(0)` to `work(count - 1)`, in any order, on this thread and the
/// global pool's idle ones, and returns once all are done. Safe on a pool
/// thread: this one works too, so it never waits for a free one.
template <typename Work> void inParallel(int count, Work work) {
  if (count == 1)
    return work(0);
  QList<int> indices(count);
  std::iota(indices.begin(), indices.end(), 0);
  QtConcurrent::blockingMap(indices, [&work](int index) { work(index); });
}
