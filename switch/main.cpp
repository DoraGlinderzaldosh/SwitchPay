#include "worker_pool.hpp"
#include "../common/frame_buffer.hpp"
#include "../common/codec.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <memory>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <unordered_map>

using namespace std;

constexpr size_t WORKER_COUNT = 4;
constexpr size_t WORK_QUEUE_CAPACITY = 256;
constexpr size_t READ_BUDGET = 64 * 1024;
constexpr size_t WRITE_BUDGET = 64 * 1024;
constexpr size_t HIGH_WATERMARK = 64 * 1024;
constexpr size_t LOW_WATERMARK = 32 * 1024;

struct Connection {
    int fd = -1;
    uint64_t id = 0;
    FrameBuffer input;
    deque<Bytes> waiting;
    map<uint64_t, Bytes> completed;
    Bytes output;
    size_t outputOffset = 0;
    uint64_t nextSequence = 0;
    uint64_t nextResponse = 0;
    bool peerClosed = false;
    bool readPaused = false;
};

size_t pendingOutput(const Connection& c) {
    return c.output.size() - c.outputOffset;
}

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1;
}

bool modifyEvents(int epollFd, const Connection& c) {
    epoll_event event{};
    if(!c.peerClosed && !c.readPaused && c.waiting.empty())
        event.events |= EPOLLIN | EPOLLRDHUP;
    if(pendingOutput(c) != 0)
        event.events |= EPOLLOUT;
    event.data.fd = c.fd;
    return epoll_ctl(epollFd, EPOLL_CTL_MOD, c.fd, &event) != -1;
}

bool appendFrame(Connection& c, const Bytes& body) {
    if(body.empty() || body.size() > MAX_FRAME_SIZE)
        return false;
    uint16_t n = static_cast<uint16_t>(body.size());
    c.output.push_back(static_cast<uint8_t>(n >> 8));
    c.output.push_back(static_cast<uint8_t>(n));
    c.output.insert(c.output.end(), body.begin(), body.end());
    if(pendingOutput(c) >= HIGH_WATERMARK)
        c.readPaused = true;
    return true;
}

bool dispatchWaiting(Connection& c, WorkerPool& pool) {
    while(!c.waiting.empty()) {
        WorkItem item{c.id, c.nextSequence, c.waiting.front()};
        if(!pool.submit(move(item)))
            break;
        c.waiting.pop_front();
        ++c.nextSequence;
    }
    return true;
}

bool flushWrites(int epollFd, Connection& c) {
    size_t sentTotal = 0;
    while(c.outputOffset < c.output.size() && sentTotal < WRITE_BUDGET) {
        size_t amount = min(c.output.size() - c.outputOffset, WRITE_BUDGET - sentTotal);
        ssize_t n = send(c.fd, c.output.data() + c.outputOffset, amount, MSG_NOSIGNAL);
        if(n > 0) {
            c.outputOffset += static_cast<size_t>(n);
            sentTotal += static_cast<size_t>(n);
            continue;
        }
        if(n == -1 && errno == EINTR) continue;
        if(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return false;
    }
    if(c.outputOffset == c.output.size()) {
        c.output.clear();
        c.outputOffset = 0;
    } else if(c.outputOffset >= 4096 && c.outputOffset >= c.output.size() / 2) {
        c.output.erase(c.output.begin(), c.output.begin() + static_cast<ptrdiff_t>(c.outputOffset));
        c.outputOffset = 0;
    }
    if(c.readPaused && pendingOutput(c) <= LOW_WATERMARK && c.waiting.empty())
        c.readPaused = false;
    return modifyEvents(epollFd, c);
}

bool readClient(int epollFd, Connection& c, WorkerPool& pool, bool peerShutdown) {
    if(c.peerClosed || c.readPaused || !c.waiting.empty())
        return true;
    uint8_t chunk[4096];
    size_t total = 0;
    while(total < READ_BUDGET) {
        size_t amount = min(sizeof(chunk), READ_BUDGET - total);
        ssize_t n = recv(c.fd, chunk, amount, 0);
        if(n > 0) {
            total += static_cast<size_t>(n);
            c.input.append(Bytes(chunk, chunk + n));
            while(true) {
                auto frame = c.input.next();
                if(!frame) return false;
                if(!frame->has_value()) break;
                auto decoded = decode(**frame);
                if(!decoded) return false;
                if(decoded->type != 0x0100 && decoded->type != 0x0400) return false;
                c.waiting.push_back(move(**frame));
            }
            dispatchWaiting(c, pool);
            if(!c.waiting.empty()) break;
        } else if(n == 0) {
            c.peerClosed = true;
            break;
        } else {
            if(errno == EINTR) continue;
            if(errno == EAGAIN || errno == EWOULDBLOCK) {
                if(peerShutdown) c.peerClosed = true;
                break;
            }
            return false;
        }
    }
    if(pendingOutput(c) && !flushWrites(epollFd, c)) return false;
    else if(!modifyEvents(epollFd, c)) return false;
    return !(c.peerClosed && pendingOutput(c) == 0 && c.nextResponse == c.nextSequence && c.waiting.empty());
}

void closeConnection(int epollFd, unordered_map<int, unique_ptr<Connection>>& connections, int fd) {
    epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    connections.erase(fd);
}

int main() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if(sigprocmask(SIG_BLOCK, &mask, nullptr) == -1) {
        perror("sigprocmask");
        return 1;
    }
    int signalFd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    int eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int serverFd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if(signalFd == -1 || eventFd == -1 || serverFd == -1) {
        perror("socket/eventfd/signalfd");
        if(signalFd != -1) close(signalFd);
        if(eventFd != -1) close(eventFd);
        if(serverFd != -1) close(serverFd);
        return 1;
    }
    int opt = 1;
    setsockopt(serverFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(8000);
    if(bind(serverFd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == -1 || listen(serverFd, SOMAXCONN) == -1) {
        perror("bind/listen");
        close(serverFd); close(eventFd); close(signalFd);
        return 1;
    }
    int epollFd = epoll_create1(EPOLL_CLOEXEC);
    if(epollFd == -1) {
        perror("epoll_create1");
        close(serverFd); close(eventFd); close(signalFd);
        return 1;
    }
    auto addFd = [epollFd](int fd, uint32_t flags) {
        epoll_event event{};
        event.events = flags;
        event.data.fd = fd;
        return epoll_ctl(epollFd, EPOLL_CTL_ADD, fd, &event) != -1;
    };
    if(!addFd(serverFd, EPOLLIN) || !addFd(eventFd, EPOLLIN) || !addFd(signalFd, EPOLLIN)) {
        perror("epoll_ctl");
        close(epollFd); close(serverFd); close(eventFd); close(signalFd);
        return 1;
    }
    WorkerPool pool(WORKER_COUNT, WORK_QUEUE_CAPACITY, eventFd);
    unordered_map<int, unique_ptr<Connection>> connections;
    uint64_t nextConnectionId = 1;
    epoll_event events[256];
    bool running = true;
    cout << "Epoll payment switch listening on 127.0.0.1:8000 with " << WORKER_COUNT << " workers\n";

    while(running) {
        int count = epoll_wait(epollFd, events, 256, -1);
        if(count == -1) {
            if(errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }
        for(int i = 0; i < count; ++i) {
            int fd = events[i].data.fd;
            uint32_t flags = events[i].events;
            if(fd == signalFd) {
                signalfd_siginfo info{};
                while(read(signalFd, &info, sizeof(info)) == sizeof(info)) {}
                running = false;
                break;
            }
            if(fd == serverFd) {
                while(true) {
                    int clientFd = accept4(serverFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if(clientFd == -1) {
                        if(errno == EINTR) continue;
                        if(errno == EAGAIN || errno == EWOULDBLOCK) break;
                        perror("accept4");
                        break;
                    }
                    auto c = make_unique<Connection>();
                    c->fd = clientFd;
                    c->id = nextConnectionId++;
                    if(!addFd(clientFd, EPOLLIN | EPOLLRDHUP)) {
                        close(clientFd);
                        continue;
                    }
                    connections.emplace(clientFd, move(c));
                }
                continue;
            }
            if(fd == eventFd) {
                uint64_t value;
                while(read(eventFd, &value, sizeof(value)) == sizeof(value)) {}
                for(WorkResult& result : pool.takeResults()) {
                    auto it = find_if(connections.begin(), connections.end(), [&](const auto& entry) {
                        return entry.second->id == result.connectionId;
                    });
                    if(it == connections.end()) continue;
                    Connection& c = *it->second;
                    Bytes body;
                    if(!result.error.empty()) {
                        Message response{};
                        response.type = 0x0110;
                        response.response = "91";
                        auto encoded = encode(response);
                        if(!encoded) {
                            closeConnection(epollFd, connections, c.fd);
                            continue;
                        }
                        body = move(*encoded);
                    } else body = move(result.body);
                    c.completed.emplace(result.sequence, move(body));
                }
                for(auto it = connections.begin(); it != connections.end();) {
                    Connection& c = *it->second;
                    while(true) {
                        auto ready = c.completed.find(c.nextResponse);
                        if(ready == c.completed.end()) break;
                        if(!appendFrame(c, ready->second)) {
                            int deadFd = c.fd;
                            ++it;
                            closeConnection(epollFd, connections, deadFd);
                            goto next_connection;
                        }
                        c.completed.erase(ready);
                        ++c.nextResponse;
                    }
                    dispatchWaiting(c, pool);
                    if(c.readPaused && pendingOutput(c) <= LOW_WATERMARK && c.waiting.empty())
                        c.readPaused = false;
                    if(!modifyEvents(epollFd, c)) {
                        int deadFd = c.fd;
                        ++it;
                        closeConnection(epollFd, connections, deadFd);
                        goto next_connection;
                    }
                    if(c.peerClosed && c.waiting.empty() && c.nextResponse == c.nextSequence && c.completed.empty() && pendingOutput(c) == 0) {
                        int deadFd = c.fd;
                        ++it;
                        closeConnection(epollFd, connections, deadFd);
                    } else ++it;
                    next_connection:;
                }
                continue;
            }
            auto it = connections.find(fd);
            if(it == connections.end()) continue;
            Connection& c = *it->second;
            bool alive = true;
            bool peerShutdown = flags & (EPOLLRDHUP | EPOLLHUP);
            if(flags & (EPOLLIN | EPOLLRDHUP | EPOLLHUP))
                alive = readClient(epollFd, c, pool, peerShutdown);
            if(alive && (flags & EPOLLOUT) && pendingOutput(c) != 0)
                alive = flushWrites(epollFd, c);
            if(alive && (flags & EPOLLERR)) alive = false;
            if(!alive) closeConnection(epollFd, connections, fd);
        }
    }

    epoll_ctl(epollFd, EPOLL_CTL_DEL, serverFd, nullptr);
    close(serverFd);
    for(auto& [fd, c] : connections) {
        epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr);
        close(fd);
    }
    connections.clear();
    pool.stop();
    close(epollFd);
    close(eventFd);
    close(signalFd);
    return 0;
}
