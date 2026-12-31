#pragma once

#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>

namespace Rgds {

// One job per worker, with a fixed callback and the slot selected at start.
// Only the render thread starts or waits. Declare this member after all the
// buffers the callback uses so destruction joins before releasing storage.
class SlotWorker {
  public:
    ~SlotWorker() {
      if(!thread.joinable())
        return;
      {
      std::lock_guard guard(mutex);
      stop = true;
      }
      signal.notify_one();
      thread.join();
      }

    template<class F>
    void start(unsigned slot, F build) {
      if(!thread.joinable())
        thread = std::thread([this, build] {
          std::unique_lock lock(mutex);
          for(;;) {
            signal.wait(lock, [this] { return pending || stop; });
            if(stop)
              return;
            const auto id = active;
            lock.unlock();
            try {
              build(id);
              }
            catch(...) {
              error = std::current_exception();
              }
            lock.lock();
            pending = false;
            signal.notify_one();
            }
          });
      wait();
      {
      std::lock_guard guard(mutex);
      pending = true;
      active = int(slot);
      }
      signal.notify_one();
      }

    int wait() {
      if(active<0)
        return -1;
      std::unique_lock lock(mutex);
      signal.wait(lock, [this] { return !pending; });
      int result = active;
      active = -1;
      if(error)
        std::rethrow_exception(error);
      return result;
      }

  private:
    std::mutex              mutex;
    std::condition_variable signal;
    std::thread             thread;
    std::exception_ptr      error;
    bool                    pending = false;
    bool                    stop = false;
    int                     active = -1;
  };
}
