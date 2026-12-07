
#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <algorithm>
#include <chrono>
#include <dirent.h>
#include <cstdlib>
#include <string>
#include <sys/time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

using namespace std;

constexpr int PORT = 8001;
constexpr int CLIENT_COUNT = 1000;
constexpr int DISCONNECT_COUNT = 500;
constexpr int SOCKET_TIMEOUT = 10;
constexpr int MAX_BODY_SIZE = 1024;

bool setTimeout(int fd) {
    timeval timeout{};
    timeout.tv_sec = SOCKET_TIMEOUT;

    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != -1 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != -1;
}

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

    if(!setTimeout(fd)) {
        close(fd);
        return -1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(PORT);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == -1) {
        close(fd);
        return -1;
    }

    return fd;
}

bool sendFrame(int fd, const vector<uint8_t>& body) {
    if(body.empty() || body.size() > MAX_BODY_SIZE)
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

    uint16_t length =
        (static_cast<uint16_t>(header[0]) << 8) | header[1];

    if(length == 0 || length > MAX_BODY_SIZE)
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
        {100, 110, 120},
        {255, 254, 253, 252, 251}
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
    atomic<int> successful{0};
    vector<thread> threads;

    for(int i = 0; i < CLIENT_COUNT; i++) {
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

    cout << "Concurrent clients successful: "
         << successful << "/" << CLIENT_COUNT << "\n";

    return successful == CLIENT_COUNT;
}

bool testBurstFairness() {
    int busyFd = connectToServer();

    if(busyFd == -1)
        return false;

    atomic<bool> stop{false};
    atomic<int> sent{0};

    vector<uint8_t> largeMessage(512, 42);

    thread busyClient([&]() {
        while(!stop.load()) {
            if(!sendFrame(busyFd, largeMessage))
                break;

            sent++;
        }
    });

    auto start = chrono::steady_clock::now();

    while(sent.load() < 10) {
        if(chrono::steady_clock::now() - start >
           chrono::seconds(5)) {
            stop = true;
            shutdown(busyFd, SHUT_RDWR);
            busyClient.join();
            close(busyFd);
            return false;
        }

        this_thread::sleep_for(chrono::milliseconds(10));
    }

    int idleFd = connectToServer();

    if(idleFd == -1) {
        stop = true;
        shutdown(busyFd, SHUT_RDWR);
        busyClient.join();
        close(busyFd);
        return false;
    }

    vector<uint8_t> message = {1, 2, 3, 4, 5};
    vector<uint8_t> response;

    auto requestStart = chrono::steady_clock::now();

    bool success = sendFrame(idleFd, message);

    if(success)
        success = receiveFrame(idleFd, response) && response == message;

    auto requestEnd = chrono::steady_clock::now();

    auto latency = chrono::duration_cast<chrono::milliseconds>(
        requestEnd - requestStart
    ).count();

    close(idleFd);

    stop = true;
    shutdown(busyFd, SHUT_RDWR);

    busyClient.join();
    close(busyFd);

    cout << "Busy client frames sent: " << sent << "\n";
    cout << "Idle client response latency: " << latency << " ms\n";

    return success && latency < 5000;
}

int countServerFds(pid_t serverPid) {
    string path = "/proc/" + to_string(serverPid) + "/fd";

    DIR* directory = opendir(path.c_str());

    if(!directory)
        return -1;

    int count = 0;
    dirent* entry;

    while((entry = readdir(directory)) != nullptr) {
        if(entry->d_name[0] >= '0' && entry->d_name[0] <= '9')
            count++;
    }

    closedir(directory);

    return count;
}

bool testMidMessageDisconnects(pid_t serverPid) {
    int baseline = -1;

    if(serverPid > 0) {
        baseline = countServerFds(serverPid);

        if(baseline == -1)
            return false;
    }

    for(int i = 0; i < DISCONNECT_COUNT; i++) {
        int fd = connectToServer();

        if(fd == -1)
            return false;

        uint8_t partialFrame[] = {
            0x00, 0x64,
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10
        };

        if(!sendAll(fd, partialFrame, sizeof(partialFrame))) {
            close(fd);
            return false;
        }

        close(fd);
    }

    if(serverPid > 0) {
        bool cleaned = false;

        for(int i = 0; i < 100; i++) {
            this_thread::sleep_for(chrono::milliseconds(100));

            int current = countServerFds(serverPid);

            if(current == baseline) {
                cleaned = true;
                break;
            }

            if(current == -1)
                return false;
        }

        if(!cleaned) {
            cerr << "Possible file descriptor leak. Baseline: "
                 << baseline << "\n";

            cerr << "Current: "
                 << countServerFds(serverPid) << "\n";

            return false;
        }
    }

    int fd = connectToServer();

    if(fd == -1)
        return false;

    vector<uint8_t> message = {10, 20, 30};
    vector<uint8_t> response;

    bool success = sendFrame(fd, message);

    if(success)
        success = receiveFrame(fd, response) && response == message;

    close(fd);

    return success;
}

int main(int argc, char* argv[]) {
    pid_t serverPid = -1;

    if(argc >= 2)
        serverPid = static_cast<pid_t>(stol(argv[1]));

    cout << "Running epoll echo tests...\n\n";

    if(!testSingleConnection()) {
        cerr << "Single connection test failed\n";
        return 1;
    }

    cout << "[PASS] Single connection\n";

    if(!testConcurrentConnections()) {
        cerr << "[FAIL] Concurrent connections\n";
        return 1;
    }

    cout << "[PASS] 1000 concurrent connections\n";

    if(!testBurstFairness()) {
        cerr << "[FAIL] Burst fairness\n";
        return 1;
    }

    cout << "[PASS] Burst fairness\n";

    if(!testMidMessageDisconnects(serverPid)) {
        cerr << "[FAIL] Mid-message disconnections\n";
        return 1;
    }

    cout << "[PASS] Mid-message disconnections\n";

    if(serverPid > 0)
        cout << "[PASS] Server file descriptor cleanup\n";
    else
        cout << "[SKIP] Exact file descriptor leak check (server PID not supplied)\n";

    cout << "\nAll epoll echo tests passed!\n";

    return 0;
}