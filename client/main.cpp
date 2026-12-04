
#include "socket_utils.hpp"
#include "codec.hpp"
#include "message.hpp"

#include <iostream>
#include <unistd.h>

int main() {
    auto connection = connectTo("127.0.0.1", "8000");

    if(!connection) {
        cerr << "Connection failed: " << connection.error() << '\n';
        return 1;
    }

    int client_fd = *connection;

    Message request{};
    request.type = 0x0100;
    request.cardNumber = "1234567890123456";
    request.amount = 1000;
    request.amountScale = 2;
    request.stan = 1234;
    request.timestamp = 2026120411370000;
    request.terminalId = "TERM0001";

    auto encoded = encode(request);

    if(!encoded) {
        cerr << "Encoding failed: " << encoded.error() << '\n';
        close(client_fd);
        return 1;
    }

    auto sent = writeFrame(client_fd, *encoded);

    if(!sent) {
        cerr << "Sending failed: " << sent.error() << '\n';
        close(client_fd);
        return 1;
    }

    cout << "Authorization request sent\n";
    cout << "STAN: " << *request.stan << '\n';

    FrameBuffer buffer;
    auto frame = readFrame(client_fd, buffer);

    if(!frame) {
        cerr << "Reading failed: " << frame.error() << '\n';
        close(client_fd);
        return 1;
    }

    if(!frame->has_value()) {
        cerr << "Server disconnected without responding\n";
        close(client_fd);
        return 1;
    }

    auto response = decode(**frame);

    if(!response) {
        cerr << "Decoding failed: " << response.error() << '\n';
        close(client_fd);
        return 1;
    }

    cout << "\nResponse received\n";
    cout << "Message type: " << hex << response->type << dec << '\n';

    if(response->response.has_value())
        cout << "Response code: " << *response->response << '\n';

    if(response->stan.has_value())
        cout << "STAN: " << *response->stan << '\n';

    bool valid = response->type == 0x0110 &&
                 response->response == optional<string>("00") &&
                 response->stan == request.stan;

    cout << "\nValidation: " << (valid ? "PASSED" : "FAILED") << '\n';

    close(client_fd);

    return valid ? 0 : 1;
}