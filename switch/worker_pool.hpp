#pragma once

#include "../common/codec.hpp"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

struct WorkItem {
    uint64_t connectionId;
    uint64_t sequence;
    Bytes body;
};

struct WorkResult {
    uint64_t connectionId;
    uint64_t sequence;
    Bytes body;
    string error;
};

class WorkerPool {
public:
    WorkerPool(size_t workerCount, size_t queueCapacity, int notificationFd);
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;
    bool submit(WorkItem item);
    vector<WorkResult> takeResults();
    void stop();

private:
    void run();
    WorkResult process(WorkItem item);
    size_t queueCapacity_;
    int notificationFd_;
    mutex workMutex_;
    condition_variable workReady_;
    deque<WorkItem> workQueue_;
    mutex resultMutex_;
    deque<WorkResult> resultQueue_;
    vector<thread> workers_;
    bool stopping_ = false;
};
