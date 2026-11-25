#pragma once

#include <condition_variable>
#include <memory.h>
#include <mutex>
#include <queue>
#include <stdlib.h>

template <typename T> class EventQueue {
private:
  std::queue<T> q;
  std::mutex mtx;
  std::condition_variable cv;

public:
  T get() {
    T tmp;
    {
      std::unique_lock<std::mutex> lock{mtx};

      cv.wait(lock, [this]() { return !q.empty(); });
      tmp = q.front();
      q.pop();
    }
    return tmp;
  }

  void put(T t) {
    {
      std::lock_guard<std::mutex> lock{mtx};
      q.push(t);
    }
    cv.notify_one();
  }
  bool is_empty() { return q.empty(); }
};
