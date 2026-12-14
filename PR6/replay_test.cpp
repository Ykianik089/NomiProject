#include "protocol.h"
#include "crypto.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

using namespace crypto;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    const int port = argc > 2 ? std::atoi(argv[2]) : PORT;
    if (port < 1 || port > 65535) return 2;

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 2; }
    sockaddr_in server{};
    server.sin_family = AF_INET;
    server.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host, &server.sin_addr) != 1 ||
        connect(sock, reinterpret_cast<sockaddr*>(&server), sizeof(server)) < 0) {
        perror("connect"); close(sock); return 2;
    }

    timeval timeout{2, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    uint8_t buffer[MAX_PACKET];
    KeyPair kp = GenerateKeyPair();
    if (!kp.pkey) { close(sock); return 2; }
    Header helloHeader = MakeHeader(PacketType::KEY_EXCHANGE, 0, PUB_SIZE);
    auto hello = MakePacket(helloHeader, kp.pub, PUB_SIZE);
    if (send(sock, hello.data(), hello.size(), 0) < 0) { perror("send"); FreeKeyPair(kp); close(sock); return 2; }
    int n = static_cast<int>(recv(sock, buffer, sizeof(buffer), 0));
    uint8_t key[KEY_SIZE] = {0};
    if (n != static_cast<int>(sizeof(Header) + PUB_SIZE) ||
        !DeriveSessionKey(kp.pkey, buffer + sizeof(Header), key)) {
        std::puts("[FAIL] handshake"); FreeKeyPair(kp); close(sock); return 1;
    }
    FreeKeyPair(kp);
    std::puts("[OK] replay test session established");

    MovementPayload movement{9.0f, 0.0f, 9.0f};
    Header h = MakeHeader(PacketType::ENCRYPTED, 1,
        static_cast<uint16_t>(ENCRYPTED_OVERHEAD + sizeof(movement)));
    auto encrypted = EncryptAES(key, 1,
        reinterpret_cast<const uint8_t*>(&movement), sizeof(movement),
        reinterpret_cast<const uint8_t*>(&h), sizeof(h));
    auto packet = MakePacket(h, encrypted.data(), static_cast<int>(encrypted.size()));
    const int firstSent = static_cast<int>(send(sock, packet.data(), packet.size(), 0));
    n = static_cast<int>(recv(sock, buffer, sizeof(buffer), 0));
    bool firstAccepted = firstSent == static_cast<int>(packet.size()) &&
                         n > static_cast<int>(sizeof(Header));
    std::printf("[%s] first copy received an encrypted reply\n", firstAccepted ? "OK" : "FAIL");

    const int replaySent = static_cast<int>(send(sock, packet.data(), packet.size(), 0));
    std::printf("[%s] exact duplicate UDP datagram sent\n",
                replaySent == static_cast<int>(packet.size()) ? "OK" : "FAIL");
    timeval shortTimeout{0, 500000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &shortTimeout, sizeof(shortTimeout));
    n = static_cast<int>(recv(sock, buffer, sizeof(buffer), 0));
    bool duplicateDropped = n < 0;
    std::printf("[%s] duplicate copy did not receive a second reply (replay guard)\n",
                duplicateDropped ? "OK" : "FAIL");

    close(sock);
    return (firstAccepted && replaySent == static_cast<int>(packet.size()) && duplicateDropped) ? 0 : 1;
}
