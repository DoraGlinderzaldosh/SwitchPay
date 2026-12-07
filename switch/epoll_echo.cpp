
#include "frame_buffer.hpp"

#include <iostream>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>

using namespace std;

constexpr size_t HIGH_WATERMARK = 64 * 1024;
constexpr size_t LOW_WATERMARK = 32 * 1024;
constexpr size_t READ_BUDGET = 64 * 1024;
constexpr size_t WRITE_BUDGET = 64 * 1024;

struct Connection {
    int fd;
    FrameBuffer readBuffer;
    Bytes writeBuffer;
    size_t writeOffset = 0;
    bool peerClosed = false;
    bool readPaused = false;
};

size_t pendingWriteBytes(const Connection& connection) {
    return connection.writeBuffer.size() - connection.writeOffset;
}

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);

    if(flags == -1)
        return false;

    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1;
}

bool modifyEvents(int epoll_fd, Connection& connection) {
    epoll_event event{};

    if(!connection.peerClosed && !connection.readPaused) {
        event.events |= EPOLLIN | EPOLLRDHUP;
    }

    if(pendingWriteBytes(connection) > 0)
        event.events |= EPOLLOUT;

    event.data.fd = connection.fd;

    return epoll_ctl(
        epoll_fd,
        EPOLL_CTL_MOD,
        connection.fd,
        &event
    ) != -1;
}

void closeConnection(
    int epoll_fd,
    int fd,
    unordered_map<int, Connection>& connections
) {
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    connections.erase(fd);
}

bool flushWrites(int epoll_fd, Connection& connection) {
    size_t written = 0;

    while(connection.writeOffset < connection.writeBuffer.size()) {
        if(written >= WRITE_BUDGET)
            break;

        size_t remaining = connection.writeBuffer.size() - connection.writeOffset;
        size_t amount = min(remaining, WRITE_BUDGET - written);

        ssize_t n = send(
            connection.fd,
            connection.writeBuffer.data() + connection.writeOffset,
            amount,
            MSG_NOSIGNAL
        );

        if(n > 0) {
            connection.writeOffset += n;
            written += n;
            continue;
        }

        if(n == -1 && errno == EINTR)
            continue;

        if(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;

        return false;
    }

    if(connection.writeOffset == connection.writeBuffer.size()) {
        connection.writeBuffer.clear();
        connection.writeOffset = 0;
    }
    else if(connection.writeOffset >= 4096 &&
            connection.writeOffset >= connection.writeBuffer.size() / 2) {
        connection.writeBuffer.erase(
            connection.writeBuffer.begin(),
            connection.writeBuffer.begin() + connection.writeOffset
        );

        connection.writeOffset = 0;
    }

    if(connection.readPaused &&
       pendingWriteBytes(connection) <= LOW_WATERMARK) {
        connection.readPaused = false;
    }

    return modifyEvents(epoll_fd, connection);
}

bool queueFrame(Connection& connection, const Bytes& body) {
    if(body.empty() || body.size() > MAX_FRAME_SIZE)
        return false;

    uint16_t length = static_cast<uint16_t>(body.size());

    connection.writeBuffer.push_back(static_cast<uint8_t>(length >> 8));
    connection.writeBuffer.push_back(static_cast<uint8_t>(length & 0xff));

    connection.writeBuffer.insert(
        connection.writeBuffer.end(),
        body.begin(),
        body.end()
    );

    if(pendingWriteBytes(connection) >= HIGH_WATERMARK)
        connection.readPaused = true;

    return true;
}

bool readConnection(
    int epoll_fd,
    Connection& connection,
    bool peerShutdown
) {
    if(connection.peerClosed || connection.readPaused)
        return true;

    uint8_t chunk[1024];
    size_t receivedBytes = 0;

    while(receivedBytes < READ_BUDGET) {
        size_t amount = min(
            sizeof(chunk),
            READ_BUDGET - receivedBytes
        );

        ssize_t n = recv(connection.fd, chunk, amount, 0);

        if(n > 0) {
            receivedBytes += n;

            Bytes received(chunk, chunk + n);
            connection.readBuffer.append(received);

            while(true) {
                auto frame = connection.readBuffer.next();

                if(!frame)
                    return false;

                if(!frame->has_value())
                    break;

                if(!queueFrame(connection, **frame))
                    return false;

                if(connection.readPaused)
                    break;
            }

            if(connection.readPaused)
                break;

            continue;
        }

        if(n == 0) {
            connection.peerClosed = true;
            break;
        }

        if(errno == EINTR)
            continue;

        if(errno == EAGAIN || errno == EWOULDBLOCK) {
            if(peerShutdown)
                connection.peerClosed = true;

            break;
        }

        return false;
    }

    if(pendingWriteBytes(connection) > 0) {
        if(!flushWrites(epoll_fd, connection))
            return false;
    }
    else if(!modifyEvents(epoll_fd, connection)) {
        return false;
    }

    if(connection.peerClosed && pendingWriteBytes(connection) == 0)
        return false;

    return true;
}

int main() {
    int server_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

    if(server_fd == -1) {
        perror("socket");
        return 1;
    }

    int opt = 1;

    if(setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
        perror("setsockopt");
        close(server_fd);
        return 1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(8001);

    if(bind(server_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == -1) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if(listen(server_fd, SOMAXCONN) == -1) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);

    if(epoll_fd == -1) {
        perror("epoll_create1");
        close(server_fd);
        return 1;
    }

    epoll_event server_event{};
    server_event.events = EPOLLIN;
    server_event.data.fd = server_fd;

    if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_fd, &server_event) == -1) {
        perror("epoll_ctl");
        close(epoll_fd);
        close(server_fd);
        return 1;
    }

    unordered_map<int, Connection> connections;
    epoll_event events[1024];

    cout << "Epoll echo server listening on port 8001\n";

    while(true) {
        int count = epoll_wait(epoll_fd, events, 1024, -1);

        if(count == -1) {
            if(errno == EINTR)
                continue;

            perror("epoll_wait");
            break;
        }

        for(int i = 0; i < count; i++) {
            int fd = events[i].data.fd;
            uint32_t flags = events[i].events;

            if(fd == server_fd) {
                while(true) {
                    int client_fd = accept4(
                        server_fd,
                        nullptr,
                        nullptr,
                        SOCK_NONBLOCK | SOCK_CLOEXEC
                    );

                    if(client_fd == -1) {
                        if(errno == EINTR)
                            continue;

                        if(errno == EAGAIN || errno == EWOULDBLOCK)
                            break;

                        perror("accept4");
                        break;
                    }

                    Connection connection{};
                    connection.fd = client_fd;

                    epoll_event client_event{};
                    client_event.events = EPOLLIN | EPOLLRDHUP;
                    client_event.data.fd = client_fd;

                    if(epoll_ctl(
                        epoll_fd,
                        EPOLL_CTL_ADD,
                        client_fd,
                        &client_event
                    ) == -1) {
                        perror("epoll_ctl client");
                        close(client_fd);
                        continue;
                    }

                    connections.emplace(client_fd, std::move(connection));
                }

                continue;
            }

            auto it = connections.find(fd);

            if(it == connections.end())
                continue;

            Connection& connection = it->second;
            bool alive = true;

            bool peerShutdown = flags & (EPOLLRDHUP | EPOLLHUP);

            if(flags & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) {
                alive = readConnection(
                    epoll_fd,
                    connection,
                    peerShutdown
                );
            }

            if(alive && (flags & EPOLLOUT)) {
                if(pendingWriteBytes(connection) > 0)
                    alive = flushWrites(epoll_fd, connection);
            }

            if(alive && (flags & EPOLLERR)) {
                int error = 0;
                socklen_t length = sizeof(error);

                if(getsockopt(
                    fd,
                    SOL_SOCKET,
                    SO_ERROR,
                    &error,
                    &length
                ) == -1) {
                    perror("getsockopt");
                }
                else if(error != 0) {
                    cerr << "Socket error: " << error << '\n';
                }

                alive = false;
            }

            if(alive && connection.peerClosed &&
               pendingWriteBytes(connection) == 0) {
                alive = false;
            }

            if(!alive)
                closeConnection(epoll_fd, fd, connections);
        }
    }

    for(auto& [fd, connection] : connections) {
        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
        close(fd);
    }

    close(epoll_fd);
    close(server_fd);

    return 0;
}
