// TelegramProbe.h — verifies an MTProxy by opening an obfuscated MTProto
// connection and validating the Telegram resPQ response to req_pq_multi.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <array>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace TelegramProbe {
    struct Result { bool verified = false; int elapsedMs = -1; std::wstring detail; };

    inline bool HexBytes(const std::wstring& hex, std::vector<unsigned char>& out) {
        if (hex.size() % 2) return false;
        auto digit = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return -1;
        };
        out.clear(); out.reserve(hex.size() / 2);
        for (size_t i = 0; i < hex.size(); i += 2) {
            int a = digit(hex[i]), b = digit(hex[i + 1]);
            if (a < 0 || b < 0) return false;
            out.push_back((unsigned char)((a << 4) | b));
        }
        return true;
    }

    inline bool RandomBytes(unsigned char* p, ULONG n) {
        return BCryptGenRandom(nullptr, p, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
    }

    class CtrCipher {
        BCRYPT_ALG_HANDLE alg_ = nullptr;
        BCRYPT_KEY_HANDLE key_ = nullptr;
        std::vector<unsigned char> object_;
        std::array<unsigned char, 16> counter_{};
        std::array<unsigned char, 16> stream_{};
        size_t used_ = 16;
    public:
        ~CtrCipher() { if (key_) BCryptDestroyKey(key_); if (alg_) BCryptCloseAlgorithmProvider(alg_, 0); }
        bool Init(const unsigned char key[32], const unsigned char iv[16]) {
            if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) return false;
            if (BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE,
                    (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) < 0) return false;
            DWORD objLen = 0, got = 0;
            if (BCryptGetProperty(alg_, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &got, 0) < 0) return false;
            object_.resize(objLen);
            if (BCryptGenerateSymmetricKey(alg_, &key_, object_.data(), objLen,
                    (PUCHAR)key, 32, 0) < 0) return false;
            memcpy(counter_.data(), iv, 16); return true;
        }
        bool Transform(unsigned char* bytes, size_t n) {
            for (size_t i = 0; i < n; ++i) {
                if (used_ == 16) {
                    ULONG got = 0;
                    if (BCryptEncrypt(key_, counter_.data(), 16, nullptr, nullptr, 0,
                            stream_.data(), 16, &got, 0) < 0 || got != 16) return false;
                    for (int j = 15; j >= 0; --j) if (++counter_[j]) break;
                    used_ = 0;
                }
                bytes[i] ^= stream_[used_++];
            }
            return true;
        }
    };

    inline void Put32(std::vector<unsigned char>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back((unsigned char)(v >> (8 * i)));
    }
    inline void Put64(std::vector<unsigned char>& b, uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back((unsigned char)(v >> (8 * i)));
    }
    inline uint32_t Get32(const unsigned char* p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    inline bool SendAll(SOCKET s, const unsigned char* p, size_t n) {
        while (n) { int k = send(s, (const char*)p, (int)(n > 0x7fffffff ? 0x7fffffff : n), 0); if (k <= 0) return false; p += k; n -= (size_t)k; }
        return true;
    }
    inline bool RecvAll(SOCKET s, unsigned char* p, size_t n) {
        while (n) { int k = recv(s, (char*)p, (int)(n > 0x7fffffff ? 0x7fffffff : n), 0); if (k <= 0) return false; p += k; n -= (size_t)k; }
        return true;
    }
    inline bool Sha256(const unsigned char* data, ULONG n, unsigned char out[32]) {
        BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
        DWORD objLen = 0, got = 0; std::vector<unsigned char> obj;
        bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0;
        if (ok) ok = BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &got, 0) >= 0;
        if (ok) { obj.resize(objLen); ok = BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) >= 0; }
        if (ok) ok = BCryptHashData(hash, (PUCHAR)data, n, 0) >= 0;
        if (ok) ok = BCryptFinishHash(hash, out, 32, 0) >= 0;
        if (hash) BCryptDestroyHash(hash); if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        return ok;
    }
    inline bool MakeCipher(const std::array<unsigned char, 64>& init,
                           const std::vector<unsigned char>& secret, bool reverse,
                           CtrCipher& cipher) {
        std::array<unsigned char, 64> source = init;
        if (reverse) std::reverse(source.begin(), source.end());
        std::vector<unsigned char> material(source.begin() + 8, source.begin() + 40);
        material.insert(material.end(), secret.begin(), secret.end());
        unsigned char key[32];
        return Sha256(material.data(), (ULONG)material.size(), key) && cipher.Init(key, source.data() + 40);
    }

    inline Result Check(const std::wstring& host, const std::wstring& port,
                        const std::wstring& secretHex, int timeoutMs = 4500, int dcId = 2) {
        Result out; auto started = std::chrono::steady_clock::now();
        std::vector<unsigned char> secret;
        if (!HexBytes(secretHex, secret) || (secret.size() != 16 && secret.size() != 17 && secret.size() < 18)) {
            out.detail = L"Invalid MTProxy secret"; return out;
        }
        bool tagged = secret.size() > 16;
        if (secret.size() >= 17 && secret[0] == 0xee) {
            out.detail = L"FakeTLS (ee) secrets are not supported by this check"; return out;
        }
        if (secret.size() == 17 && secret[0] != 0xdd) {
            out.detail = L"Unknown tagged MTProxy secret format"; return out;
        }
        if (tagged) secret.erase(secret.begin()); // 17-byte tagged keys carry transport mode in byte 0.
        if (secret.size() != 16) { out.detail = L"Unsupported MTProxy secret format"; return out; }

        WSADATA wd{}; if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) { out.detail = L"Winsock unavailable"; return out; }
        std::string h(host.begin(), host.end()), p(port.begin(), port.end());
        addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
        addrinfo* list = nullptr;
        if (getaddrinfo(h.c_str(), p.c_str(), &hints, &list) != 0 || !list) { WSACleanup(); out.detail = L"DNS lookup failed"; return out; }
        SOCKET sock = INVALID_SOCKET;
        u_long nonblock = 1;
        for (auto* a = list; a; a = a->ai_next) {
            sock = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (sock == INVALID_SOCKET) continue;
            DWORD ms = (DWORD)timeoutMs;
            if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&ms, sizeof(ms)) == SOCKET_ERROR ||
                setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (char*)&ms, sizeof(ms)) == SOCKET_ERROR) {
                closesocket(sock); sock = INVALID_SOCKET; continue;
            }
            nonblock = 1;
            if (ioctlsocket(sock, FIONBIO, &nonblock) == SOCKET_ERROR) {
                closesocket(sock); sock = INVALID_SOCKET; continue;
            }
            int rc = connect(sock, a->ai_addr, (int)a->ai_addrlen);
            int connectError = rc == SOCKET_ERROR ? WSAGetLastError() : 0;
            if (rc == SOCKET_ERROR && (connectError == WSAEWOULDBLOCK || connectError == WSAEINPROGRESS)) {
                fd_set wr; FD_ZERO(&wr); FD_SET(sock, &wr); timeval tv{timeoutMs/1000, (timeoutMs%1000)*1000};
                rc = select(0, nullptr, &wr, nullptr, &tv);
                int err = 1, len = sizeof(err); if (rc > 0) getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*)&err, &len); rc = (rc > 0 && err == 0) ? 0 : SOCKET_ERROR;
            }
            if (rc == 0) break;
            closesocket(sock); sock = INVALID_SOCKET;
        }
        freeaddrinfo(list);
        if (sock == INVALID_SOCKET) { WSACleanup(); out.detail = L"Proxy TCP connection failed"; return out; }
        nonblock = 0; ioctlsocket(sock, FIONBIO, &nonblock);

        std::array<unsigned char, 64> init{};
        bool good = false;
        for (int tries = 0; tries < 32 && !good; ++tries) {
            if (!RandomBytes(init.data(), (ULONG)init.size())) break;
            uint32_t first = Get32(init.data());
            good = init[0] != 0xef && init[4] != 0 && first != 0xdddddddd && first != 0xeeeeeeee && first != 0x20544547 && first != 0x44414548 && first != 0x54534f50;
        }
        if (!good) { closesocket(sock); WSACleanup(); out.detail = L"Could not initialize MTProto transport"; return out; }
        uint32_t transport = tagged ? 0xdddddddd : 0xefefefef;
        for (int i = 0; i < 4; ++i) init[56+i] = (unsigned char)(transport >> (8*i));
        std::int16_t dc = (std::int16_t)dcId; memcpy(init.data() + 60, &dc, 2);
        CtrCipher enc, dec;
        if (!MakeCipher(init, secret, false, enc) || !MakeCipher(init, secret, true, dec)) {
            closesocket(sock); WSACleanup(); out.detail = L"Crypto initialization failed"; return out;
        }
        auto encryptedInit = init;
        if (!enc.Transform(encryptedInit.data(), encryptedInit.size())) { closesocket(sock); WSACleanup(); out.detail = L"Crypto initialization failed"; return out; }
        std::array<unsigned char, 64> wireInit = init; memcpy(wireInit.data()+56, encryptedInit.data()+56, 8);
        good = SendAll(sock, wireInit.data(), wireInit.size());

        std::array<unsigned char, 16> nonce{}; good = good && RandomBytes(nonce.data(), (ULONG)nonce.size());
        std::vector<unsigned char> packet(8, 0);
        auto ticks = std::chrono::system_clock::now().time_since_epoch();
        uint64_t msgId = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(ticks).count() << 32;
        Put64(packet, msgId); Put32(packet, 20); // length of req_pq_multi + nonce
        packet.insert(packet.end(), {0xf1, 0x8e, 0x7e, 0xbe}); packet.insert(packet.end(), nonce.begin(), nonce.end());
        std::vector<unsigned char> frame;
        if (tagged) { Put32(frame, (uint32_t)packet.size()); frame.insert(frame.end(), packet.begin(), packet.end()); }
        else { frame.push_back(0xef); frame.push_back((unsigned char)(packet.size()/4)); frame.insert(frame.end(), packet.begin(), packet.end()); }
        good = good && enc.Transform(frame.data(), frame.size()) && SendAll(sock, frame.data(), frame.size());

        std::vector<unsigned char> response;
        if (good && tagged) {
            unsigned char hdr[4]; good = RecvAll(sock, hdr, 4) && dec.Transform(hdr, 4);
            uint32_t len = good ? Get32(hdr) : 0; good = good && len >= 40 && len <= 4096;
            if (good) { response.resize(len); good = RecvAll(sock, response.data(), len) && dec.Transform(response.data(), len); }
        } else if (good) {
            unsigned char b = 0; good = RecvAll(sock, &b, 1) && dec.Transform(&b, 1);
            unsigned int words = b;
            if (good && b == 0x7f) { unsigned char n[3]; good = RecvAll(sock, n, 3) && dec.Transform(n, 3); words = (unsigned)n[0] | ((unsigned)n[1]<<8) | ((unsigned)n[2]<<16); }
            size_t len = (size_t)words * 4; good = good && len >= 40 && len <= 4096;
            if (good) { response.resize(len); good = RecvAll(sock, response.data(), len) && dec.Transform(response.data(), len); }
        }
        if (sock != INVALID_SOCKET) closesocket(sock); WSACleanup();
        if (good && response.size() >= 40 && Get32(response.data()+20) == 0x05162463 && memcmp(response.data()+24, nonce.data(), nonce.size()) == 0) {
            out.verified = true;
            out.elapsedMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
            out.detail = L"Telegram MTProto handshake verified (DC " + std::to_wstring(dcId) + L")";
        } else { out.detail = L"No valid Telegram MTProto handshake response"; }
        return out;
    }
}
