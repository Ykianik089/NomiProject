#include "crypto.h"
#include <openssl/kdf.h>
#include <openssl/crypto.h>
#include <cstring>
#include <limits>

namespace crypto {

KeyPair GenerateKeyPair() {
    KeyPair kp{};
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
    if (!ctx) return kp;

    size_t publicLen = PUB_SIZE;
    const bool ok = EVP_PKEY_keygen_init(ctx) > 0 &&
                    EVP_PKEY_keygen(ctx, &kp.pkey) > 0 &&
                    EVP_PKEY_get_raw_public_key(kp.pkey, kp.pub, &publicLen) > 0 &&
                    publicLen == PUB_SIZE;
    EVP_PKEY_CTX_free(ctx);

    if (!ok) {
        if (kp.pkey) EVP_PKEY_free(kp.pkey);
        kp.pkey = nullptr;
        OPENSSL_cleanse(kp.pub, sizeof(kp.pub));
    }
    return kp;
}

void FreeKeyPair(KeyPair& kp) {
    if (kp.pkey) {
        EVP_PKEY_free(kp.pkey);
        kp.pkey = nullptr;
    }
    OPENSSL_cleanse(kp.pub, sizeof(kp.pub));
}

bool DeriveSessionKey(EVP_PKEY* mine, const uint8_t peerPub[PUB_SIZE], uint8_t outKey[KEY_SIZE]) {
    if (!mine || !peerPub || !outKey) return false;

    EVP_PKEY* peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peerPub, PUB_SIZE);
    if (!peer) return false;

    uint8_t secret[KEY_SIZE] = {0};
    size_t secretLen = sizeof(secret);
    EVP_PKEY_CTX* deriveCtx = EVP_PKEY_CTX_new(mine, nullptr);
    bool ok = deriveCtx &&
              EVP_PKEY_derive_init(deriveCtx) > 0 &&
              EVP_PKEY_derive_set_peer(deriveCtx, peer) > 0 &&
              EVP_PKEY_derive(deriveCtx, secret, &secretLen) > 0 &&
              secretLen == KEY_SIZE;
    EVP_PKEY_CTX_free(deriveCtx);
    EVP_PKEY_free(peer);

    if (!ok) {
        OPENSSL_cleanse(secret, sizeof(secret));
        return false;
    }

    EVP_PKEY_CTX* hkdfCtx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    if (!hkdfCtx) {
        OPENSSL_cleanse(secret, sizeof(secret));
        return false;
    }

    size_t keyLen = KEY_SIZE;
    ok = EVP_PKEY_derive_init(hkdfCtx) > 0 &&
         EVP_PKEY_CTX_set_hkdf_md(hkdfCtx, EVP_sha256()) > 0 &&
         EVP_PKEY_CTX_set1_hkdf_key(hkdfCtx, secret, static_cast<int>(secretLen)) > 0 &&
         EVP_PKEY_CTX_add1_hkdf_info(
             hkdfCtx, reinterpret_cast<const unsigned char*>("game-udp-v1"), 11) > 0 &&
         EVP_PKEY_derive(hkdfCtx, outKey, &keyLen) > 0 &&
         keyLen == KEY_SIZE;

    EVP_PKEY_CTX_free(hkdfCtx);
    OPENSSL_cleanse(secret, sizeof(secret));
    if (!ok) OPENSSL_cleanse(outKey, KEY_SIZE);
    return ok;
}

std::vector<uint8_t> EncryptAES(const uint8_t key[KEY_SIZE], uint64_t counter,
                                const uint8_t* plain, int plainLen,
                                const uint8_t* aad, int aadLen) {
    if (!key || plainLen < 0 || (plainLen > 0 && !plain) || !aad || aadLen < 0 || counter == 0) return {};
    if (plainLen > std::numeric_limits<int>::max() - NONCE_SIZE - TAG_SIZE) return {};
    static const uint8_t emptyInput = 0;
    if (!plain) plain = &emptyInput;

    // nonce = 4 нулевых байта || 8-байтовый счётчик в big-endian.
    // В приложении клиент использует младшую половину пространства счётчиков,
    // сервер — старшую (бит 63 установлен), что разделяет направления передачи.
    uint8_t nonce[NONCE_SIZE] = {0};
    for (int i = 0; i < 8; ++i) {
        nonce[NONCE_SIZE - 1 - i] = static_cast<uint8_t>((counter >> (8 * i)) & 0xff);
    }

    std::vector<uint8_t> out(NONCE_SIZE + static_cast<size_t>(plainLen) + TAG_SIZE);
    std::memcpy(out.data(), nonce, NONCE_SIZE);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return {};

    int written = 0;
    int finalWritten = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key, nonce) == 1 &&
              (aadLen == 0 || EVP_EncryptUpdate(ctx, nullptr, &written, aad, aadLen) == 1);
    if (ok && plainLen > 0) {
        ok = EVP_EncryptUpdate(ctx, out.data() + NONCE_SIZE, &written, plain, plainLen) == 1;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, out.data() + NONCE_SIZE + written, &finalWritten) == 1 &&
             EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG_SIZE,
                                 out.data() + NONCE_SIZE + plainLen) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) out.clear();
    return out;
}

bool DecryptAES(const uint8_t key[KEY_SIZE], const uint8_t* packet, int packetLen,
                const uint8_t* aad, int aadLen, std::vector<uint8_t>& outPlain) {
    outPlain.clear();
    if (!key || !packet || packetLen < NONCE_SIZE + TAG_SIZE || !aad || aadLen < 0) return false;

    const int cipherLen = packetLen - NONCE_SIZE - TAG_SIZE;
    const uint8_t* nonce = packet;
    const uint8_t* cipherText = packet + NONCE_SIZE;
    const uint8_t* tag = packet + NONCE_SIZE + cipherLen;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    outPlain.resize(static_cast<size_t>(cipherLen > 0 ? cipherLen : 1));
    int written = 0;
    int finalWritten = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key, nonce) == 1 &&
              (aadLen == 0 || EVP_DecryptUpdate(ctx, nullptr, &written, aad, aadLen) == 1);
    if (ok && cipherLen > 0) {
        ok = EVP_DecryptUpdate(ctx, outPlain.data(), &written, cipherText, cipherLen) == 1;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, TAG_SIZE,
                                 const_cast<uint8_t*>(tag)) == 1 &&
             EVP_DecryptFinal_ex(ctx, outPlain.data() + written, &finalWritten) > 0;
    }
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) {
        if (!outPlain.empty()) OPENSSL_cleanse(outPlain.data(), outPlain.size());
        outPlain.clear();
        return false;
    }
    outPlain.resize(static_cast<size_t>(written + finalWritten));
    return true;
}

} // namespace crypto
