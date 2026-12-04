#include "socket_utils.hpp"
#include "codec.hpp"
#include "message.hpp"

#include <iostream>
#include <thread>
#include <vector>
#include <atomic>
#include <unistd.h>

void runClient(int startStan, int count, atomic<int>& sent, atomic<int>& successful, atomic<int>& failed, atomic<int>& notSent, bool verbose) {
    auto connection = connectTo("127.0.0.1", "8000");

    if(!connection) {
        cerr << "Connection failed: " << connection.error() << '\n';
        notSent += count;
        return;
    }

    int client_fd = *connection;
    FrameBuffer buffer;

    for(int i = 0; i < count; i++) {
        Message request{};
        request.type = 0x0100;
        request.cardNumber = "1234567890123456";
        request.amount = 1000;
        request.amountScale = 2;
        request.stan = startStan + i;
        request.timestamp = 2026120411370000;
        request.terminalId = "TERM0001";

        auto encoded = encode(request);

        if(!encoded) {
            cerr << "Encoding failed: " << encoded.error() << '\n';
            failed++;
            continue;
        }

        auto result = writeFrame(client_fd, *encoded);

        if(!result) {
            cerr << "Sending failed: " << result.error() << '\n';
            failed++;
            notSent += count - i - 1;
            break;
        }

        sent++;

        auto frame = readFrame(client_fd, buffer);

        if(!frame) {
            cerr << "Reading failed: " << frame.error() << '\n';
            failed++;
            notSent += count - i - 1;
            break;
        }

        if(!frame->has_value()) {
            cerr << "Server disconnected without responding\n";
            failed++;
            notSent += count - i - 1;
            break;
        }

        auto response = decode(**frame);

        if(!response) {
            cerr << "Decoding failed: " << response.error() << '\n';
            failed++;
            continue;
        }

        bool valid = response->type == 0x0110 &&
                     response->response == optional<string>("00") &&
                     response->stan == request.stan;

        if(valid) {
            successful++;

            if(verbose) {
                cout << "Response received\n";
                cout << "Message type: " << hex << response->type << dec << '\n';
                cout << "Response code: " << *response->response << '\n';
                cout << "STAN: " << *response->stan << '\n';
            }
        } else {
            failed++;
            cerr << "Invalid response for STAN: " << *request.stan << '\n';
        }
    }

    close(client_fd);
}

int main(int argc, char* argv[]) {
    int totalRequests = 1;
    int connections = 1;

    try {
        if(argc > 1) totalRequests = stoi(argv[1]);
        if(argc > 2) connections = stoi(argv[2]);
    } catch(...) {
        cerr << "Invalid arguments\n";
        return 1;
    }

    if(argc > 3 || totalRequests <= 0 || connections <= 0 ||
       connections > totalRequests || totalRequests > 9999) {
        cerr << "Usage: ./build/client [requests] [connections]\n";
        return 1;
    }

    atomic<int> sent = 0;
    atomic<int> successful = 0;
    atomic<int> failed = 0;
    atomic<int> notSent = 0;

    vector<thread> workers;

    int startStan = 1;
    int base = totalRequests / connections;
    int remainder = totalRequests % connections;

    for(int i = 0; i < connections; i++) {
        int count = base + (i < remainder);

        workers.emplace_back(
            runClient,
            startStan,
            count,
            ref(sent),
            ref(successful),
            ref(failed),
            ref(notSent),
            totalRequests == 1
        );

        startStan += count;
    }

    for(auto& worker : workers) {
        worker.join();
    }

    cout << "\n========== LOAD TEST RESULTS ==========\n";
    cout << "Total requests:     " << totalRequests << '\n';
    cout << "Requests sent:      " << sent << '\n';
    cout << "Successful:         " << successful << '\n';
    cout << "Failed:             " << failed << '\n';
    cout << "Not sent:           " << notSent << '\n';
    cout << "=======================================\n";

    return successful == totalRequests && failed == 0 && notSent == 0 ? 0 : 1;
}
