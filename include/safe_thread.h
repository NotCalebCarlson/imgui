#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

template <typename S> class AutoLock {
  private:
    std::mutex &mutex;
    S &shared_data;

  public:
    AutoLock(S &shared_data, std::mutex &mutex) : shared_data(shared_data), mutex(mutex) {
        this->mutex.lock();
    }

    ~AutoLock() { this->mutex.unlock(); }

    AutoLock(const AutoLock &) = delete;
    AutoLock &operator=(const AutoLock &) = delete;

    S *operator->() { return &this->shared_data; }
};

template <typename S> class SafeThread {
  public:
    enum ThreadType { MASTER, CHILD };

    std::atomic<bool> running{false};

  private:
    S &shared_data;
    std::function<void(SafeThread<S> *)> thread_function;
    std::thread thread;
    std::mutex mutex;
    std::atomic<bool> requesting_stop{false};
    std::mutex thread_id_mutex;
    std::thread::id master_thread;
    std::thread::id child_thread;

    bool CallingFrom(ThreadType intended_caller) {
        std::lock_guard<std::mutex> lock(this->thread_id_mutex);
        std::thread::id this_thread = std::this_thread::get_id();
        if (intended_caller == SafeThread::MASTER) {
            return this_thread == this->master_thread;
        } else if (intended_caller == SafeThread::CHILD) {
            return this_thread == this->child_thread;
        } else {
            return false;
        }
    }

  public:
    SafeThread(S &shared_data, std::function<void(SafeThread<S> *)> thread_function)
        : shared_data(shared_data), thread_function(std::move(thread_function)) {
        this->master_thread = std::this_thread::get_id();
    }

    ~SafeThread() {
        if (this->thread.joinable()) {
            this->requesting_stop.store(true);
            this->thread.join();
        }
    }

    // Prevent accidental copying or moving (since thread_id_mutex and std::mutex aren't movable)
    SafeThread(const SafeThread &) = delete;
    SafeThread &operator=(const SafeThread &) = delete;

    void Start() {
        if (!this->CallingFrom(MASTER)) {
            std::cout
                << "[WARN] SafeThread::Start() can only be called from the thread this object was "
                   "created in.\n\t(No calling SafeThread::Start() from child threads.)"
                << std::endl;
            return;
        }
        if (this->thread.joinable()) {
            std::cout
                << "[WARN] SafeThread::Start() called while thread is still active or unjoined."
                << std::endl;
            return;
        }

        this->requesting_stop.store(false);
        this->running.store(true);

        // Wrap thread_function so 'running' automatically flips to false when it finishes
        this->thread = std::thread([this]() {
            {
                std::lock_guard<std::mutex> lock(this->thread_id_mutex);
                this->child_thread = std::this_thread::get_id();
            }
            this->thread_function(this);
            this->running.store(false);
        });
    }

    bool SoftJoin() {
        if (!this->CallingFrom(MASTER)) {
            std::cout
                << "[WARN] SafeThread::SoftJoin() can only be called from the thread this object "
                   "was created in.\n\t(No calling SafeThread::SoftJoin() from child threads.)"
                << std::endl;
        }
        if (!this->running.load() && this->thread.joinable()) {
            this->thread.join();
            this->requesting_stop.store(false);
            return true;
        }
        return false;
    }

    void HardJoin() {
        if (!this->CallingFrom(MASTER)) {
            std::cout
                << "[WARN] SafeThread::HardJoin() can only be called from the thread this object "
                   "was created in.\n\t(No calling SafeThread::HardJoin() from child threads.)"
                << std::endl;
            return;
        }
        if (this->thread.joinable()) {
            this->thread.join();
            this->requesting_stop.store(false);
            this->running.store(false);
        }
    }

    void RequestStop() {
        if (!this->CallingFrom(MASTER)) {
            std::cout << "[WARN] SafeThread::RequestStop() can only be called from the thread this "
                         "object was created in.\n\t(No calling SafeThread::RequestStop() from "
                         "child threads.)"
                      << std::endl;
            return;
        }
        this->requesting_stop.store(true);
    }

    bool MasterRequestingStop(int delay_msec = 0, int delay_repetitions = 1) {
        if (!this->CallingFrom(CHILD)) {
            std::cout << "[WARN] SafeThread::MasterRequestingStop() can only be called from within "
                         "the running child thread.\n\t(No calling "
                         "SafeThread::MasterRequestingStop() from the master thread.)"
                      << std::endl;
            return false;
        }

        for (int i = 0; i < delay_repetitions; i++) {
            if (this->requesting_stop.load()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_msec));
        }
        return this->requesting_stop.load();
    }

    AutoLock<S> Lock() { return AutoLock<S>(this->shared_data, this->mutex); }
};
