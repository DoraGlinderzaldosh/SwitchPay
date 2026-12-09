#include "worker_pool.hpp"
#include "../common/socket_utils.hpp"
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <sys/eventfd.h>
#include <unistd.h>

WorkerPool::WorkerPool(size_t workerCount, size_t queueCapacity, int notificationFd)
    : queueCapacity_(queueCapacity), notificationFd_(notificationFd) {
    if(workerCount == 0 || queueCapacity == 0)
        throw runtime_error("Worker count and queue capacity must be positive");
    workers_.reserve(workerCount);
    for(size_t i = 0; i < workerCount; ++i)
        workers_.emplace_back(&WorkerPool::run, this);
}

WorkerPool::~WorkerPool() {
    stop();
}

bool WorkerPool::submit(WorkItem item) {
    lock_guard<mutex> lock(workMutex_);
    if(stopping_ || workQueue_.size() >= queueCapacity_)
        return false;
    workQueue_.push_back(move(item));
    workReady_.notify_one();
    return true;
}

vector<WorkResult> WorkerPool::takeResults() {
    vector<WorkResult> results;
    lock_guard<mutex> lock(resultMutex_);
    results.reserve(resultQueue_.size());
    while(!resultQueue_.empty()) {
        results.push_back(move(resultQueue_.front()));
        resultQueue_.pop_front();
    }
    return results;
}

void WorkerPool::stop() {
    {
        lock_guard<mutex> lock(workMutex_);
        if(stopping_)
            return;
        stopping_ = true;
    }
    workReady_.notify_all();
    for(thread& worker : workers_)
        if(worker.joinable()) worker.join();
    workers_.clear();
}

WorkResult WorkerPool::process(WorkItem item) {
    WorkResult result{item.connectionId, item.sequence, {}, {}};
    auto issuer = connectTo("127.0.0.1", "9000");
    if(!issuer) {
        result.error = issuer.error();
        return result;
    }
    int fd = *issuer;
    auto sent = writeFrame(fd, item.body);
    if(!sent) {
        result.error = sent.error();
        close(fd);
        return result;
    }
    FrameBuffer buffer;
    auto response = readFrame(fd, buffer);
    close(fd);
    if(!response) {
        result.error = response.error();
        return result;
    }
    if(!response->has_value()) {
        result.error = "Issuer disconnected without responding";
        return result;
    }
    result.body = move(**response);
    return result;
}

void WorkerPool::run() {
    while(true) {
        WorkItem item;
        {
            unique_lock<mutex> lock(workMutex_);
            workReady_.wait(lock, [this] { return stopping_ || !workQueue_.empty(); });
            if(stopping_ && workQueue_.empty())
                return;
            item = move(workQueue_.front());
            workQueue_.pop_front();
        }
        WorkResult result = process(move(item));
        {
            lock_guard<mutex> lock(resultMutex_);
            resultQueue_.push_back(move(result));
        }
        uint64_t one = 1;
        while(write(notificationFd_, &one, sizeof(one)) == -1 && errno == EINTR) {}
    }
}
