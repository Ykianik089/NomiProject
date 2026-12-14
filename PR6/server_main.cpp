#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <limits>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <openssl/crypto.h>
#include "protocol.h"
#include "crypto.h"

using namespace crypto;

struct Session {
    uint8_t key[KEY_SIZE] = {0};
    uint64_t sendCounter = 0; // для сервера всегда используется бит 63
    ReplayWindow clientReplayWindow;

    ~Session() { OPENSSL_cleanse(key, sizeof(key)); }
    Session() = default;
    Session(const Session& other) {
        std::memcpy(key, other.key, KEY_SIZE);
        sendCounter = other.sendCounter;
        clientReplayWindow = other.clientReplayWindow;
    }
    Session& operator=(const Session& other) {
        if (this != &other) {
            OPENSSL_cleanse(key, sizeof(key));
            std::memcpy(key, other.key, KEY_SIZE);
            sendCounter = other.sendCounter;
            clientReplayWindow = other.clientReplayWindow;
        }
        return *this;
    }
};

static std::string AddressKey(const sockaddr_in& addr) {
    char ip[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
    return std::string(ip) + ":" + std::to_string(ntohs(addr.sin_port));
}

int main(int argc, char** argv) {
    const int port = argc > 1 ? std::atoi(argv[1]) : PORT;
    if (port < 1 || port > 65535) { std::fprintf(stderr, "Invalid UDP port\n"); return 1; }
    const int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0) {
        perror("bind"); close(sock); return 1;
    }

    std::map<std::string, Session> sessions;
    std::printf("Server listening on UDP %d\n", port);
    std::fflush(stdout);

    uint8_t buffer[MAX_PACKET];
    while (true) {
        sockaddr_in from{};
        socklen_t fromLen = sizeof(from);
        const int received = static_cast<int>(recvfrom(
            sock, buffer, sizeof(buffer), 0,
            reinterpret_cast<sockaddr*>(&from), &fromLen));
        if (received < static_cast<int>(sizeof(Header))) continue;

        Header header{};
        std::memcpy(&header, buffer, sizeof(header));
        const uint16_t seq = HeaderSequence(header);
        const uint16_t bodySize = HeaderPayloadSize(header);
        const int actualBodySize = received - static_cast<int>(sizeof(Header));
        if (bodySize != actualBodySize) {
            std::printf("[%s] BAD_LENGTH seq=%u\n", AddressKey(from).c_str(), seq);
            std::fflush(stdout);
            continue;
        }

        const std::string peer = AddressKey(from);
        std::printf("[%s] RX type=%u seq=%u bytes=%d\n", peer.c_str(),
                    static_cast<unsigned>(header.type), seq, received);
        if (header.type == PacketType::KEY_EXCHANGE) {
            if (bodySize != PUB_SIZE) continue;

            KeyPair serverKeys = GenerateKeyPair();
            Session freshSession;
            if (!serverKeys.pkey ||
                !DeriveSessionKey(serverKeys.pkey, buffer + sizeof(Header), freshSession.key)) {
                FreeKeyPair(serverKeys);
                std::printf("[%s] KEY_DERIVE_FAIL\n", peer.c_str());
                continue;
            }

            auto existing = sessions.find(peer);
            if (existing == sessions.end()) sessions.emplace(peer, freshSession);
            else existing->second = freshSession;

            Header responseHeader = MakeHeader(PacketType::KEY_EXCHANGE, seq, PUB_SIZE);
            auto response = MakePacket(responseHeader, serverKeys.pub, PUB_SIZE);
            sendto(sock, response.data(), response.size(), 0,
                   reinterpret_cast<sockaddr*>(&from), fromLen);
            FreeKeyPair(serverKeys);
            std::printf("[%s] KEY_EXCHANGE_OK (X25519 + HKDF-SHA256)\n", peer.c_str());
        } else if (header.type == PacketType::ENCRYPTED) {
            auto sessionIt = sessions.find(peer);
            if (sessionIt == sessions.end()) { std::fflush(stdout); continue; }

            std::vector<uint8_t> plain;
            if (!DecryptAES(sessionIt->second.key,
                            buffer + sizeof(Header), actualBodySize,
                            buffer, sizeof(Header), plain)) {
                std::printf("[%s] AUTH_FAIL seq=%u\n", peer.c_str(), seq);
                std::fflush(stdout);
                continue;
            }

            Session& session = sessionIt->second;
            if (!AcceptSequence(session.clientReplayWindow, seq)) {
                std::printf("[%s] REPLAY_DROP seq=%u\n", peer.c_str(), seq);
                std::fflush(stdout);
                continue;
            }

            if (plain.size() == sizeof(MovementPayload)) {
                MovementPayload movement{};
                std::memcpy(&movement, plain.data(), sizeof(movement));
                std::printf("[%s] MOVEMENT seq=%u (%.1f, %.1f, %.1f)\n",
                            peer.c_str(), seq, movement.x, movement.y, movement.z);

                if (session.sendCounter >= ((1ull << 63) - 1)) {
                    std::printf("[%s] NONCE_COUNTER_EXHAUSTED\n", peer.c_str());
                    std::fflush(stdout);
                    continue;
                }
                Header responseHeader = MakeHeader(
                    PacketType::ENCRYPTED, seq,
                    static_cast<uint16_t>(ENCRYPTED_OVERHEAD + plain.size()));
                auto encrypted = EncryptAES(
                    session.key, (1ull << 63) | (++session.sendCounter),
                    plain.data(), static_cast<int>(plain.size()),
                    reinterpret_cast<const uint8_t*>(&responseHeader), sizeof(responseHeader));
                if (encrypted.empty()) continue;
                auto response = MakePacket(responseHeader, encrypted.data(),
                                           static_cast<int>(encrypted.size()));
                sendto(sock, response.data(), response.size(), 0,
                       reinterpret_cast<sockaddr*>(&from), fromLen);
            }
        }
        std::fflush(stdout);
    }

    close(sock);
    return 0;
}
