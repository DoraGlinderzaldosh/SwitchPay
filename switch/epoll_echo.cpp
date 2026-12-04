#include "frame_buffer.hpp"

#include <iostream>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>

using namespace std;

struct Connection {
    int fd;
    FrameBuffer readBuffer;
    Bytes writeBuffer;
    size_t writeOffset = 0;
    bool peerClosed = false;
};

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);

    if(flags == -1)
        return false;

    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1;
}

bool modifyEvents(int epoll_fd, int fd, bool writable) {
    epoll_event event{};
    event.events = EPOLLIN;
    if(writable)
    event.events |= EPOLLOUT;
    event.data.fd = fd;

    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &event) != -1;
}

void closeConnection(int epoll_fd, int fd, unordered_map<int, Connection>& connections) {
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    connections.erase(fd);
}

bool flushWrites(int epoll_fd, Connection& connection) {
    while(connection.writeOffset < connection.writeBuffer.size()) {
        ssize_t n = send(
            connection.fd,
            connection.writeBuffer.data() + connection.writeOffset,
            connection.writeBuffer.size() - connection.writeOffset,
            MSG_NOSIGNAL
        );

        if(n > 0) {
            connection.writeOffset += n;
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

        return modifyEvents(epoll_fd, connection.fd, false);
    }

    return modifyEvents(epoll_fd, connection.fd, true);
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

    return true;
}

bool readConnection(int epoll_fd, Connection& connection) {
    uint8_t chunk[1024];

    while(true) {
        ssize_t n = recv(connection.fd, chunk, sizeof(chunk), 0);

        if(n > 0) {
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
            }

            continue;
        }

        if(n == 0) {
            connection.peerClosed = true;
            break;
        }

        if(errno == EINTR)
            continue;

        if(errno == EAGAIN || errno == EWOULDBLOCK)
            break;

        return false;
    }

    if(!connection.writeBuffer.empty()) {
        if(!flushWrites(epoll_fd, connection))
            return false;
    }

    if(connection.peerClosed && connection.writeBuffer.empty())
        return false;

    return true;
}

int main() {
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);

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

    if(!setNonBlocking(server_fd)) {
        perror("fcntl");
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

                    epoll_event client_event{};
                    client_event.events = EPOLLIN;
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

                    connections.try_emplace(client_fd, client_fd);
                }

                continue;
            }

            auto it = connections.find(fd);

            if(it == connections.end())
                continue;

            bool alive = true;

            if(flags & EPOLLIN)
                alive = readConnection(epoll_fd, it->second);

            if(alive && (flags & EPOLLOUT))
                alive = flushWrites(epoll_fd, it->second);

            if(flags & (EPOLLERR | EPOLLHUP))
                alive = false;

            if(alive && it->second.peerClosed && it->second.writeBuffer.empty())
                alive = false;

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
