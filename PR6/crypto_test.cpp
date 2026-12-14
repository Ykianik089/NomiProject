#include "crypto.h"
#include "protocol.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace crypto;

static bool Equal(const std::vector<uint8_t>& actual, const uint8_t* expected, size_t expectedLen) {
    return actual.size() == expectedLen &&
           (expectedLen == 0 || std::memcmp(actual.data(), expected, expectedLen) == 0);
}

int main() {
    KeyPair client = GenerateKeyPair();
    KeyPair server = GenerateKeyPair();
    uint8_t clientKey[KEY_SIZE] = {0};
    uint8_t serverKey[KEY_SIZE] = {0};
    bool keysOk = client.pkey && server.pkey &&
        DeriveSessionKey(client.pkey, server.pub, clientKey) &&
        DeriveSessionKey(server.pkey, client.pub, serverKey) &&
        std::memcmp(clientKey, serverKey, KEY_SIZE) == 0;
    std::printf("[%s] X25519 + HKDF-SHA256: session keys match\n", keysOk ? "OK" : "FAIL");
    if (!keysOk) return 1;

    const char* message = "MOVEMENT x=12.5 y=0.0 z=7.3";
    Header header = MakeHeader(PacketType::ENCRYPTED, 1,
        static_cast<uint16_t>(ENCRYPTED_OVERHEAD + std::strlen(message)));
    auto encrypted = EncryptAES(clientKey, 1,
        reinterpret_cast<const uint8_t*>(message), static_cast<int>(std::strlen(message)),
        reinterpret_cast<const uint8_t*>(&header), sizeof(header));
    std::vector<uint8_t> plain;
    bool decryptOk = !encrypted.empty() && DecryptAES(serverKey, encrypted.data(),
        static_cast<int>(encrypted.size()), reinterpret_cast<const uint8_t*>(&header),
        sizeof(header), plain) && Equal(plain, reinterpret_cast<const uint8_t*>(message), std::strlen(message));
    std::printf("[%s] AES-256-GCM: encrypt/decrypt round trip\n", decryptOk ? "OK" : "FAIL");

    auto alteredCiphertext = encrypted;
    alteredCiphertext[NONCE_SIZE + 1] ^= 0x40;
    bool cipherRejected = !DecryptAES(serverKey, alteredCiphertext.data(),
        static_cast<int>(alteredCiphertext.size()), reinterpret_cast<const uint8_t*>(&header),
        sizeof(header), plain);
    std::printf("[%s] modified ciphertext is rejected (GCM tag)\n", cipherRejected ? "OK" : "FAIL");

    Header alteredHeader = header;
    alteredHeader.seq ^= htons(1);
    bool headerRejected = !DecryptAES(serverKey, encrypted.data(),
        static_cast<int>(encrypted.size()), reinterpret_cast<const uint8_t*>(&alteredHeader),
        sizeof(alteredHeader), plain);
    std::printf("[%s] modified header is rejected (AAD)\n", headerRejected ? "OK" : "FAIL");

    bool shortPacketRejected = !DecryptAES(serverKey, encrypted.data(), 3,
        reinterpret_cast<const uint8_t*>(&header), sizeof(header), plain);
    std::printf("[%s] truncated packet is rejected\n", shortPacketRejected ? "OK" : "FAIL");

    ReplayWindow replayWindow;
    const bool firstSequenceAccepted = AcceptSequence(replayWindow, 100);
    const bool gapAccepted = AcceptSequence(replayWindow, 102);
    const bool reorderedPacketAccepted = AcceptSequence(replayWindow, 101);
    const bool duplicateSequenceRejected = !AcceptSequence(replayWindow, 101);
    const bool stalePacketRejected = !AcceptSequence(replayWindow, 1);
    ReplayWindow wrapWindow;
    const bool wrapStartAccepted = AcceptSequence(wrapWindow, 65535);
    const bool sequenceWrapHandled = AcceptSequence(wrapWindow, 0);
    const bool replayOk = firstSequenceAccepted && gapAccepted && reorderedPacketAccepted &&
                          duplicateSequenceRejected && stalePacketRejected && wrapStartAccepted &&
                          sequenceWrapHandled;
    std::printf("[%s] replay window rejects duplicates and stale packets\n", replayOk ? "OK" : "FAIL");
    std::printf("[%s] reordered packets and sequence wraparound are handled\n",
                (reorderedPacketAccepted && sequenceWrapHandled) ? "OK" : "FAIL");

    FreeKeyPair(client);
    FreeKeyPair(server);
    return (decryptOk && cipherRejected && headerRejected && shortPacketRejected && replayOk) ? 0 : 1;
}
