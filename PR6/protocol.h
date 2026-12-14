#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <arpa/inet.h>

#pragma pack(push, 1)
enum class PacketType : uint8_t {
    MOVEMENT = 1,
    SHOOT = 2,
    ACK = 3,
    KEY_EXCHANGE = 10,
    ENCRYPTED = 11
};

// Поля seq и payloadSize передаются в сетевом порядке байтов.
struct Header {
    PacketType type;
    uint16_t seq;
    uint16_t payloadSize;
};

struct MovementPayload { float x, y, z; };
#pragma pack(pop)

constexpr int PORT = 9000;
constexpr int MAX_PACKET = 1200;
constexpr int ENCRYPTED_OVERHEAD = 12 + 16; // nonce + GCM tag

inline Header MakeHeader(PacketType type, uint16_t seq, uint16_t payloadSize = 0) {
    return Header{type, htons(seq), htons(payloadSize)};
}

inline uint16_t HeaderSequence(const Header& h) { return ntohs(h.seq); }
inline uint16_t HeaderPayloadSize(const Header& h) { return ntohs(h.payloadSize); }

struct ReplayWindow {
    uint16_t highest = 0;
    uint64_t bitmap = 0;
    bool initialized = false;
};

inline bool AcceptSequence(ReplayWindow& window, uint16_t sequence) {
    if (!window.initialized) {
        window.highest = sequence;
        window.bitmap = 1;
        window.initialized = true;
        return true;
    }

    const uint16_t forward = static_cast<uint16_t>(sequence - window.highest);
    if (forward == 0) return false; // точный повтор последнего номера

    if (forward < 0x8000) { // новый номер, в том числе через 65535 -> 0
        window.bitmap = forward >= 64 ? 1 : ((window.bitmap << forward) | 1);
        window.highest = sequence;
        return true;
    }

    const uint16_t age = static_cast<uint16_t>(window.highest - sequence);
    if (age >= 64) return false; // пакет за пределами окна
    const uint64_t bit = (uint64_t{1} << age);
    if ((window.bitmap & bit) != 0) return false; // уже видели этот номер
    window.bitmap |= bit;
    return true; // перестановка в пределах окна допустима
}

inline std::vector<uint8_t> MakePacket(const Header& h, const uint8_t* body, int len) {
    if (len < 0) return {};
    std::vector<uint8_t> p(sizeof(Header) + static_cast<size_t>(len));
    std::memcpy(p.data(), &h, sizeof(Header));
    if (len > 0 && body != nullptr) {
        std::memcpy(p.data() + sizeof(Header), body, static_cast<size_t>(len));
    }
    return p;
}
