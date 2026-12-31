// SpeedTester.h — Telegram protocol reachability and connection quality.
#pragma once
#include <string>
#include <vector>
#include <cmath>
#include <algorithm>
#include "PingService.h"

namespace SpeedTester {

    struct ParsedProxy { std::wstring server, port, secret; bool valid = false; };

    inline ParsedProxy ParseInput(const std::wstring& raw) {
        ParsedProxy out;
        std::wstring s = raw;
        // Trim whitespace
        while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
        while (!s.empty() && iswspace(s.back())) s.pop_back();
        if (s.empty()) return out;

        if (s.find(L"tg://proxy") != std::wstring::npos || s.find(L"/proxy?") != std::wstring::npos) {
            auto getParam = [&](const std::wstring& key) -> std::wstring {
                size_t q = s.find(L'?');
                if (q == std::wstring::npos) return L"";
                std::wstring query = s.substr(q + 1);
                size_t pos = 0;
                while (pos < query.size()) {
                    size_t amp = query.find(L'&', pos);
                    std::wstring pair = query.substr(pos, amp == std::wstring::npos ? std::wstring::npos : amp - pos);
                    size_t eq = pair.find(L'=');
                    if (eq != std::wstring::npos && pair.substr(0, eq) == key) return pair.substr(eq + 1);
                    if (amp == std::wstring::npos) break;
                    pos = amp + 1;
                }
                return L"";
            };
            out.server = getParam(L"server");
            out.port = getParam(L"port");
            out.secret = getParam(L"secret");
        } else {
            // server:port[:secret]
            size_t first = s.find(L':');
            if (first == std::wstring::npos) return out;
            size_t second = s.find(L':', first + 1);
            out.server = s.substr(0, first);
            out.port = (second == std::wstring::npos) ? s.substr(first + 1) : s.substr(first + 1, second - first - 1);
            if (second != std::wstring::npos) out.secret = s.substr(second + 1);
        }
        if (out.server.empty() || out.port.empty()) return out;
        for (wchar_t c : out.port) if (!iswdigit(c)) return out;
        out.valid = true;
        return out;
    }

    enum class Quality { Excellent, Good, Fair, Poor, Offline };

    struct Result {
        int avgMs = -1, minMs = -1, maxMs = -1;
        double jitterMs = 0.0;
        double packetLossPct = 0.0; // probe failures; retained name for old UI call sites.
        Quality quality = Quality::Offline;
        int samplesOk = 0, samplesTotal = 0;
        bool telegramVerified = false;
        std::wstring verificationDetail;
        std::wstring resolvedIp;
        int dnsLookupMs = -1;
    };

    inline Result Run(const ParsedProxy& proxy, int sampleCount = 4) {
        Result r;
        r.samplesTotal = sampleCount;
        std::vector<int> samples;
        std::string host = PingService::ToNarrow(proxy.server);
        std::string port = PingService::ToNarrow(proxy.port);

        // Resolve the host once up front — gives us the IP to display and a
        // real DNS lookup time, same info the Android app's connection
        // details panel shows.
        {
            WSADATA wsaData; WSAStartup(MAKEWORD(2,2), &wsaData);
            addrinfo hints = {}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
            addrinfo* result = nullptr;
            auto dnsStart = std::chrono::steady_clock::now();
            if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) == 0 && result) {
                auto dnsEnd = std::chrono::steady_clock::now();
                r.dnsLookupMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(dnsEnd - dnsStart).count();
                char ipBuf[INET6_ADDRSTRLEN] = {};
                void* addrPtr = nullptr;
                if (result->ai_family == AF_INET) addrPtr = &((sockaddr_in*)result->ai_addr)->sin_addr;
                else if (result->ai_family == AF_INET6) addrPtr = &((sockaddr_in6*)result->ai_addr)->sin6_addr;
                if (addrPtr && inet_ntop(result->ai_family, addrPtr, ipBuf, sizeof(ipBuf))) {
                    int len = MultiByteToWideChar(CP_UTF8, 0, ipBuf, -1, nullptr, 0);
                    std::wstring wip(len, L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, ipBuf, -1, &wip[0], len);
                    if (!wip.empty() && wip.back() == L'\0') wip.pop_back();
                    r.resolvedIp = wip;
                }
                freeaddrinfo(result);
            }
        }

        for (int i = 0; i < sampleCount; ++i) {
            ProxyItem item; item.server = proxy.server; item.port = proxy.port; item.secret = proxy.secret;
            auto probe = TelegramProbe::Check(item.server, item.port, item.secret);
            r.verificationDetail = probe.detail;
            if (probe.verified) samples.push_back(probe.elapsedMs);
        }
        r.samplesOk = (int)samples.size();
        r.packetLossPct = sampleCount > 0 ? (100.0 * (sampleCount - r.samplesOk) / sampleCount) : 100.0;

        if (samples.empty()) {
            r.quality = Quality::Offline;
            return r;
        }
        r.telegramVerified = true;

        long long sum = 0;
        r.minMs = samples[0];
        r.maxMs = samples[0];
        for (int v : samples) {
            sum += v;
            r.minMs = (std::min)(r.minMs, v);
            r.maxMs = (std::max)(r.maxMs, v);
        }
        r.avgMs = (int)(sum / (long long)samples.size());

        double variance = 0.0;
        for (int v : samples) { double d = v - r.avgMs; variance += d * d; }
        variance /= samples.size();
        r.jitterMs = std::sqrt(variance);

        if (r.packetLossPct > 20.0) r.quality = Quality::Poor;
        else if (r.avgMs <= 100 && r.packetLossPct == 0.0) r.quality = Quality::Excellent;
        else if (r.avgMs <= 250 && r.packetLossPct <= 5.0) r.quality = Quality::Good;
        else if (r.avgMs <= 500) r.quality = Quality::Fair;
        else r.quality = Quality::Poor;

        return r;
    }

}
