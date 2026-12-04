
#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

using namespace std;

bool sendAll(int fd, const uint8_t* data, size_t size) {
    size_t sent = 0;

    while(sent < size) {
        ssize_t n = send(fd, data + sent, size - sent, MSG_NOSIGNAL);

        if(n > 0) {
            sent += n;
            continue;
        }

        if(n == -1 && errno == EINTR)
            continue;

        return false;
    }

    return true;
}

bool receiveAll(int fd, uint8_t* data, size_t size) {
    size_t received = 0;

    while(received < size) {
        ssize_t n = recv(fd, data + received, size - received, 0);

        if(n > 0) {
            received += n;
            continue;
        }

        if(n == -1 && errno == EINTR)
            continue;

        return false;
    }

    return true;
}

int connectToServer() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if(fd == -1)
        return -1;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(8001);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == -1) {
        close(fd);
        return -1;
    }

    return fd;
}

bool sendFrame(int fd, const vector<uint8_t>& body) {
    if(body.empty() || body.size() > 1024)
        return false;

    uint16_t length = static_cast<uint16_t>(body.size());

    vector<uint8_t> frame = {
        static_cast<uint8_t>(length >> 8),
        static_cast<uint8_t>(length & 0xff)
    };

    frame.insert(frame.end(), body.begin(), body.end());

    return sendAll(fd, frame.data(), frame.size());
}

bool receiveFrame(int fd, vector<uint8_t>& body) {
    uint8_t header[2];

    if(!receiveAll(fd, header, 2))
        return false;

    uint16_t length = (static_cast<uint16_t>(header[0]) << 8) | header[1];

    if(length == 0 || length > 1024)
        return false;

    body.resize(length);

    return receiveAll(fd, body.data(), body.size());
}

bool testSingleConnection() {
    int fd = connectToServer();

    if(fd == -1)
        return false;

    vector<vector<uint8_t>> messages = {
        {1, 2, 3, 4},
        {10, 20, 30, 40, 50},
        {100, 110, 120}
    };

    for(const auto& message : messages) {
        if(!sendFrame(fd, message)) {
            close(fd);
            return false;
        }

        vector<uint8_t> response;

        if(!receiveFrame(fd, response) || response != message) {
            close(fd);
            return false;
        }
    }

    close(fd);
    return true;
}

bool testConcurrentConnections() {
    const int clientCount = 100;
    atomic<int> successful{0};

    vector<thread> threads;

    for(int i = 0; i < clientCount; i++) {
        threads.emplace_back([i, &successful]() {
            int fd = connectToServer();

            if(fd == -1)
                return;

            vector<uint8_t> message = {
                static_cast<uint8_t>(i >> 8),
                static_cast<uint8_t>(i & 0xff),
                10,
                20,
                30
            };

            bool success = sendFrame(fd, message);

            vector<uint8_t> response;

            if(success)
                success = receiveFrame(fd, response) && response == message;

            if(success)
                successful++;

            close(fd);
        });
    }

    for(auto& thread : threads)
        thread.join();

    cout << "Concurrent clients successful: " << successful << "/" << clientCount << "\n";

    return successful == clientCount;
}

int main() {
    cout << "Running epoll echo tests...\n";

    if(!testSingleConnection()) {
        cerr << "Single connection test failed\n";
        return 1;
    }

    cout << "Single connection test passed\n";

    if(!testConcurrentConnections()) {
        cerr << "Concurrent connection test failed\n";
        return 1;
    }

    cout << "Concurrent connection test passed\n";
    cout << "All epoll echo tests passed\n";

    return 0;
}
