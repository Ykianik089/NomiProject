#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <thread>
#include <chrono>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <openssl/crypto.h>
#include "protocol.h"
#include "crypto.h"

using namespace crypto;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    const int port = argc > 2 ? std::atoi(argv[2]) : PORT;
    if (port < 1 || port > 65535) { std::fprintf(stderr, "Invalid UDP port\n"); return 1; }
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }

    timeval timeout{2, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in server{};
    server.sin_family = AF_INET;
    server.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host, &server.sin_addr) != 1) {
        std::fprintf(stderr, "Invalid IPv4 address: %s\n", host);
        close(sock); return 1;
    }
    if (connect(sock, reinterpret_cast<sockaddr*>(&server), sizeof(server)) < 0) {
        perror("connect"); close(sock); return 1;
    }

    KeyPair clientKeys = GenerateKeyPair();
    if (!clientKeys.pkey) { std::puts("key generation failed"); close(sock); return 1; }

    uint16_t sequence = 0;
    Header handshakeHeader = MakeHeader(PacketType::KEY_EXCHANGE, sequence++, PUB_SIZE);
    auto handshakePacket = MakePacket(handshakeHeader, clientKeys.pub, PUB_SIZE);
    if (send(sock, handshakePacket.data(), handshakePacket.size(), 0) < 0) {
        perror("send handshake"); FreeKeyPair(clientKeys); close(sock); return 1;
    }

    uint8_t buffer[MAX_PACKET];
    const int handshakeSize = static_cast<int>(recv(sock, buffer, sizeof(buffer), 0));
    if (handshakeSize != static_cast<int>(sizeof(Header) + PUB_SIZE)) {
        std::puts("handshake failed: no valid server response");
        FreeKeyPair(clientKeys); close(sock); return 1;
    }

    Header serverHandshakeHeader{};
    std::memcpy(&serverHandshakeHeader, buffer, sizeof(serverHandshakeHeader));
    uint8_t sessionKey[KEY_SIZE] = {0};
    if (serverHandshakeHeader.type != PacketType::KEY_EXCHANGE ||
        HeaderPayloadSize(serverHandshakeHeader) != PUB_SIZE ||
        HeaderSequence(serverHandshakeHeader) != 0 ||
        !DeriveSessionKey(clientKeys.pkey, buffer + sizeof(Header), sessionKey)) {
        std::puts("handshake failed: invalid key exchange response");
        FreeKeyPair(clientKeys); close(sock); return 1;
    }
    FreeKeyPair(clientKeys);
    std::puts("[OK] X25519 handshake; HKDF-SHA256 session key derived");

    uint64_t sendCounter = 0;
    for (int i = 0; i < 5; ++i) {
        MovementPayload movement{1.0f * i, 0.0f, 2.0f * i};
        if (sendCounter >= ((1ull << 63) - 1)) {
            std::puts("nonce counter exhausted"); break;
        }

        Header header = MakeHeader(
            PacketType::ENCRYPTED, sequence,
            static_cast<uint16_t>(ENCRYPTED_OVERHEAD + sizeof(MovementPayload)));
        auto encrypted = EncryptAES(
            sessionKey, ++sendCounter,
            reinterpret_cast<const uint8_t*>(&movement), sizeof(movement),
            reinterpret_cast<const uint8_t*>(&header), sizeof(header));
        if (encrypted.empty()) {
            std::puts("encryption failed"); break;
        }
        auto packet = MakePacket(header, encrypted.data(), static_cast<int>(encrypted.size()));
        const uint16_t sentSeq = sequence++;
        if (send(sock, packet.data(), packet.size(), 0) < 0) {
            perror("send encrypted packet"); break;
        }

        const int replySize = static_cast<int>(recv(sock, buffer, sizeof(buffer), 0));
        if (replySize <= static_cast<int>(sizeof(Header))) {
            std::printf("[FAIL] timeout waiting for reply seq=%u\n", sentSeq);
        } else {
            Header replyHeader{};
            std::memcpy(&replyHeader, buffer, sizeof(replyHeader));
            std::vector<uint8_t> plain;
            const int bodyLen = replySize - static_cast<int>(sizeof(Header));
            const bool validLength = HeaderPayloadSize(replyHeader) == bodyLen;
            const bool ok = validLength && replyHeader.type == PacketType::ENCRYPTED &&
                HeaderSequence(replyHeader) == sentSeq &&
                DecryptAES(sessionKey, buffer + sizeof(Header), bodyLen,
                           buffer, sizeof(Header), plain) &&
                plain.size() == sizeof(MovementPayload);

            if (ok) {
                MovementPayload echoed{};
                std::memcpy(&echoed, plain.data(), sizeof(echoed));
                std::printf("[OK] reply seq=%u decrypted: (%.1f, %.1f, %.1f)\n",
                            sentSeq, echoed.x, echoed.y, echoed.z);
            } else {
                std::printf("[FAIL] reply seq=%u rejected\n", sentSeq);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    OPENSSL_cleanse(sessionKey, sizeof(sessionKey));
    close(sock);
    return 0;
}
