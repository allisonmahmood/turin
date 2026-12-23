/** @fileoverview Splits one image operation over every core. */
#pragma once

#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <memory>

/// Runs `work(0)` to `work(count - 1)`, in any order, and returns once all are
/// done. This thread works through them itself, helped by the global pool's
/// threads that are idle now. It never waits for one to come free, so work on
/// the pool can split itself too, on however few cores; QtConcurrent's
/// blockingMap() only waits, and two of those can wait for each other.
template <typename Work> void inParallel(int count, const Work &work) {
  struct Progress {
    std::atomic<int> next = 0;
    std::atomic<int> done = 0;
  };
  const auto progress = std::make_shared<Progress>();
  // A helper that starts late finds nothing left and never touches `work`,
  // which may be gone by then.
  const auto help = [progress, count, &work] {
    for (int index = progress->next++; index < count; index = progress->next++) {
      work(index);
      if (++progress->done == count)
        progress->done.notify_one();
    }
  };
  QThreadPool &pool = *QThreadPool::globalInstance();
  for (int helpers = std::min(count, pool.maxThreadCount()) - 1;
       helpers > 0 && pool.tryStart(help); --helpers) {
  }
  help();
  for (int done = progress->done; done < count; done = progress->done)
    progress->done.wait(done);
}
