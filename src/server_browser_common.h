#pragma once
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sbt {

static constexpr uint32_t kCacheMagic       = 0x56535447u; // "GTSV"
static constexpr uint32_t kCacheVersionV1   = 1;
static constexpr uint32_t kCacheVersionV2   = 2;
static constexpr size_t   kMaxCachedServers = 16384;

enum CategoryBit : uint16_t {
    CAT_NONE     = 0,
    CAT_INTERNET = 1u << 0,
    CAT_FAVORITE = 1u << 1,
    CAT_HISTORY  = 1u << 2,
    CAT_LAN      = 1u << 3,
    CAT_FRIENDS  = 1u << 4,
    CAT_ALL      = CAT_INTERNET | CAT_FAVORITE | CAT_HISTORY | CAT_LAN | CAT_FRIENDS
};

#pragma pack(push, 1)
struct CachedServerEntryV1 {
    uint32_t ipNet;
    uint16_t portHost;
    uint16_t lastPlayers;
};

struct CachedServerEntry {
    uint32_t ipNet;       // IPv4 in network byte order
    uint16_t portHost;    // Query port (A2S_INFO) in host byte order
    uint16_t lastPlayers; // Populated-first sorting priority
    uint16_t catMask;     // CategoryBit bitmask
    uint16_t gamePort;    // Connection port in host byte order
};
#pragma pack(pop)

struct ParsedServer {
    int         ping       = 0;
    std::string name;
    std::string desc;
    std::string map;
    int         players    = 0;
    int         maxplayers = 0;
    int         botplayers = 0;
    bool        pass       = false;
    uint32_t    lastplayed = 0;
    std::string address;
    std::string gm;
    std::string workshopid;
    bool        isAnon     = true;
    std::string netVersion;
    std::string loc;
    std::string gmcat;
    uint16_t    catMask    = CAT_NONE;
    uint64_t    queryKey   = 0;
    uint32_t    ipNet      = 0;
    uint16_t    queryPort  = 0;
    uint16_t    gamePort   = 0;
};

static inline uint64_t MakeAddrKey(uint32_t ipNet, uint16_t portHost) {
    return (uint64_t(ipNet) << 16) | uint64_t(portHost);
}

static inline uint16_t CategoryFromName(const char* cat) {
    if (!cat || !cat[0]) return CAT_INTERNET;
    if (_stricmp(cat, "internet") == 0) return CAT_INTERNET;
    if (_stricmp(cat, "favorite") == 0 || _stricmp(cat, "favorites") == 0) return CAT_FAVORITE;
    if (_stricmp(cat, "history")  == 0) return CAT_HISTORY;
    if (_stricmp(cat, "lan")      == 0) return CAT_LAN;
    if (_stricmp(cat, "friends")  == 0) return CAT_FRIENDS;
    return CAT_INTERNET;
}

static inline bool ParseIpPort(const char* addrStr, uint32_t& ipNetOut, uint16_t& portHostOut) {
    if (!addrStr) return false;
    const char* colon = std::strchr(addrStr, ':');
    if (!colon) return false;
    char ipBuf[64];
    size_t ipLen = static_cast<size_t>(colon - addrStr);
    if (ipLen < 7 || ipLen >= sizeof(ipBuf)) return false;
    std::memcpy(ipBuf, addrStr, ipLen);
    ipBuf[ipLen] = '\0';

    IN_ADDR ia{};
    if (inet_pton(AF_INET, ipBuf, &ia) != 1) return false;
    int port = std::atoi(colon + 1);
    if (port <= 0 || port > 65535) return false;

    ipNetOut    = ia.S_un.S_addr;
    portHostOut = static_cast<uint16_t>(port);
    return true;
}

static inline bool ReadCString(const uint8_t* buf, size_t len, size_t& pos, std::string& out) {
    if (pos >= len) return false;
    const uint8_t* nul = static_cast<const uint8_t*>(std::memchr(buf + pos, 0, len - pos));
    if (!nul) return false;
    size_t slen = static_cast<size_t>(nul - (buf + pos));
    out.assign(reinterpret_cast<const char*>(buf + pos), slen);
    pos += slen + 1;
    return true;
}

static inline void ParseGModKeywords(const std::string& kw, ParsedServer& out) {
    size_t pos = 0;
    const size_t n = kw.size();
    while (pos < n) {
        while (pos < n && (kw[pos] == ' ' || kw[pos] == ',' || kw[pos] == ';')) ++pos;
        if (pos >= n) break;
        size_t end = pos;
        while (end < n && kw[end] != ' ' && kw[end] != ',' && kw[end] != ';') ++end;
        std::string tok = kw.substr(pos, end - pos);
        pos = end;

        if (tok.size() > 3 && tok.compare(0, 3, "gm:") == 0) {
            out.gm = tok.substr(3);
        } else if (tok.size() > 5 && tok.compare(0, 5, "gmws:") == 0) {
            out.workshopid = tok.substr(5);
        } else if (tok.size() > 4 && tok.compare(0, 4, "loc:") == 0) {
            out.loc = tok.substr(4);
        } else if (tok.size() > 4 && tok.compare(0, 4, "gmc:") == 0) {
            out.gmcat = tok.substr(4);
        }
    }
}

static inline bool ParseA2SInfoPacket(const uint8_t* buf, size_t len, uint32_t ipNet, uint16_t portHost, int pingMs, ParsedServer& out) {
    if (len < 20) return false;
    if (buf[0] != 0xFF || buf[1] != 0xFF || buf[2] != 0xFF || buf[3] != 0xFF || buf[4] != 0x49) return false;

    size_t pos = 6; // skip header(4) + 0x49(1) + protocol(1)
    std::string folder, versionStr;
    if (!ReadCString(buf, len, pos, out.name)) return false;
    if (!ReadCString(buf, len, pos, out.map))  return false;
    if (!ReadCString(buf, len, pos, folder))   return false;
    if (!ReadCString(buf, len, pos, out.desc)) return false;

    if (pos + 9 > len) return false;
    uint16_t appId = 0;
    std::memcpy(&appId, buf + pos, 2); pos += 2;
    if (appId != 4000 && folder != "garrysmod") return false;

    int rawPlayers = buf[pos++];
    int rawMax     = buf[pos++];
    int rawBots    = buf[pos++];
    if (rawMax <= 1) return false;
    out.maxplayers = std::clamp(rawMax, 2, 128);
    out.players    = std::clamp(rawPlayers, 0, 128);
    out.botplayers = std::clamp(rawBots, 0, out.players);
    uint8_t srvType = buf[pos++];
    (void)buf[pos++];
    out.pass       = (buf[pos++] != 0);
    (void)buf[pos++];

    if (!ReadCString(buf, len, pos, versionStr)) return false;

    out.ping       = std::clamp(pingMs, 1, 1999);
    out.lastplayed = 0;
    out.isAnon     = true;
    out.workshopid = "0";
    out.netVersion.clear();
    for (unsigned char ch : versionStr) {
        if (ch >= '0' && ch <= '9') {
            out.netVersion.push_back(static_cast<char>(ch));
        }
    }

    uint16_t gamePort = portHost;
    uint64_t steamId  = 0;

    if (pos < len) {
        uint8_t edf = buf[pos++];
        if (edf & 0x80) {
            if (pos + 2 <= len) { std::memcpy(&gamePort, buf + pos, 2); pos += 2; }
        }
        if (edf & 0x10) {
            if (pos + 8 <= len) {
                std::memcpy(&steamId, buf + pos, 8); pos += 8;
                uint32_t accType = static_cast<uint32_t>((steamId >> 52) & 0xFu);
                uint32_t accId   = static_cast<uint32_t>(steamId & 0xFFFFFFFFu);
                out.isAnon = (accType != 3u || accId == 0u);
            }
        }
        if (edf & 0x40) {
            if (pos + 2 <= len) {
                pos += 2;
                std::string stvName;
                ReadCString(buf, len, pos, stvName);
            }
        }
        if (edf & 0x20) {
            std::string keywords;
            if (ReadCString(buf, len, pos, keywords)) {
                ParseGModKeywords(keywords, out);
            }
        }
    }

    if (srvType == 'l' && out.desc.compare(0, 4, "[L] ") != 0) {
        out.desc = "[L] " + out.desc;
    }

    IN_ADDR ia{};
    ia.S_un.S_addr = ipNet;
    char ipStr[32] = {};
    inet_ntop(AF_INET, &ia, ipStr, sizeof(ipStr));
    char addrBuf[48] = {};
    uint16_t finalPort = gamePort ? gamePort : portHost;
    std::snprintf(addrBuf, sizeof(addrBuf), "%s:%u", ipStr, unsigned(finalPort));
    out.address   = addrBuf;
    out.queryKey  = MakeAddrKey(ipNet, portHost);
    out.ipNet     = ipNet;
    out.queryPort = portHost;
    out.gamePort  = finalPort;

    if (out.gm.empty()) out.gm = out.desc;
    return !out.name.empty() && out.maxplayers > 1;
}

static constexpr uint8_t kA2SQuery[25] = {
    0xFF,0xFF,0xFF,0xFF,'T',
    'S','o','u','r','c','e',' ','E','n','g','i','n','e',' ','Q','u','e','r','y',0x00
};

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

static inline void DisableUdpConnReset(SOCKET sock) {
    BOOL newBehavior = FALSE;
    DWORD bytesReturned = 0;
    WSAIoctl(sock, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior),
             nullptr, 0, &bytesReturned, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// Pipe IPC protocol between d3d9.dll (gmod.exe) and gmodturbo_probe.exe (VPN)
// ---------------------------------------------------------------------------
static constexpr uint32_t kProbePipeMagic = 0x47545052u; // "GTPR"

enum ProbeMsgType : uint16_t {
    PROBE_CMD_SAMPLE      = 1,
    PROBE_CMD_SWEEP       = 2,
    PROBE_CMD_ADD_TARGETS = 3,
    PROBE_CMD_ADDR        = 4,
    PROBE_CMD_STOP        = 5,
    PROBE_CMD_QUIT        = 6,

    PROBE_EVT_SAMPLE_RES  = 101,
    PROBE_EVT_SERVER      = 102,
    PROBE_EVT_SWEEP_DONE  = 103,
    PROBE_EVT_ADDR_SERVER = 104,
    PROBE_EVT_ADDR_DONE   = 105
};

#pragma pack(push, 1)
struct ProbeMsgHdr {
    uint32_t magic;
    uint16_t type;
    uint16_t reserved;
    uint32_t gen;
    uint32_t payloadBytes;
};

struct ProbeSweepHeader {
    uint32_t pps;
    uint32_t workers;
    uint16_t queryCat;
    uint16_t flags; // bit 0 = lanBcast
};

struct ProbeSampleRes {
    uint32_t hits;
    uint32_t sent;
};

struct ProbeSweepDone {
    uint32_t got;
    uint32_t sent;
    uint32_t totalMs;
};

struct ProbeAddrReq {
    uint32_t ipNet;
    uint16_t explicitPort;
    uint16_t reserved;
};
#pragma pack(pop)

static inline void AppendU16(std::vector<uint8_t>& buf, uint16_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 2);
}

static inline void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 4);
}

static inline void AppendStr(std::vector<uint8_t>& buf, const std::string& s) {
    uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    AppendU16(buf, len);
    if (len > 0) buf.insert(buf.end(), s.data(), s.data() + len);
}

static inline void SerializeParsedServer(const ParsedServer& s, std::vector<uint8_t>& out) {
    AppendU32(out, s.ipNet);
    AppendU16(out, s.queryPort);
    AppendU16(out, s.gamePort);
    AppendU16(out, s.catMask);
    AppendU16(out, static_cast<uint16_t>(std::clamp(s.ping, 0, 65535)));
    AppendU16(out, static_cast<uint16_t>(std::clamp(s.players, 0, 65535)));
    AppendU16(out, static_cast<uint16_t>(std::clamp(s.maxplayers, 0, 65535)));
    AppendU16(out, static_cast<uint16_t>(std::clamp(s.botplayers, 0, 65535)));
    AppendU32(out, s.lastplayed);
    out.push_back(s.pass ? 1 : 0);
    out.push_back(s.isAnon ? 1 : 0);
    AppendStr(out, s.name);
    AppendStr(out, s.desc);
    AppendStr(out, s.map);
    AppendStr(out, s.address);
    AppendStr(out, s.gm);
    AppendStr(out, s.workshopid);
    AppendStr(out, s.netVersion);
    AppendStr(out, s.loc);
    AppendStr(out, s.gmcat);
}

static inline bool ReadU16(const uint8_t* p, size_t len, size_t& pos, uint16_t& v) {
    if (pos + 2 > len) return false;
    std::memcpy(&v, p + pos, 2);
    pos += 2;
    return true;
}

static inline bool ReadU32(const uint8_t* p, size_t len, size_t& pos, uint32_t& v) {
    if (pos + 4 > len) return false;
    std::memcpy(&v, p + pos, 4);
    pos += 4;
    return true;
}

static inline bool ReadStr(const uint8_t* p, size_t len, size_t& pos, std::string& s) {
    uint16_t slen = 0;
    if (!ReadU16(p, len, pos, slen)) return false;
    if (pos + slen > len) return false;
    s.assign(reinterpret_cast<const char*>(p + pos), slen);
    pos += slen;
    return true;
}

static inline bool DeserializeParsedServer(const uint8_t* p, size_t len, ParsedServer& s) {
    size_t pos = 0;
    uint16_t ping = 0, players = 0, maxp = 0, botp = 0;
    if (!ReadU32(p, len, pos, s.ipNet)) return false;
    if (!ReadU16(p, len, pos, s.queryPort)) return false;
    if (!ReadU16(p, len, pos, s.gamePort)) return false;
    if (!ReadU16(p, len, pos, s.catMask)) return false;
    if (!ReadU16(p, len, pos, ping)) return false;
    if (!ReadU16(p, len, pos, players)) return false;
    if (!ReadU16(p, len, pos, maxp)) return false;
    if (!ReadU16(p, len, pos, botp)) return false;
    if (!ReadU32(p, len, pos, s.lastplayed)) return false;
    if (pos + 2 > len) return false;
    s.pass   = (p[pos++] != 0);
    s.isAnon = (p[pos++] != 0);
    s.ping       = ping;
    s.players    = players;
    s.maxplayers = maxp;
    s.botplayers = botp;
    s.queryKey   = MakeAddrKey(s.ipNet, s.queryPort);
    if (!ReadStr(p, len, pos, s.name)) return false;
    if (!ReadStr(p, len, pos, s.desc)) return false;
    if (!ReadStr(p, len, pos, s.map)) return false;
    if (!ReadStr(p, len, pos, s.address)) return false;
    if (!ReadStr(p, len, pos, s.gm)) return false;
    if (!ReadStr(p, len, pos, s.workshopid)) return false;
    if (!ReadStr(p, len, pos, s.netVersion)) return false;
    if (!ReadStr(p, len, pos, s.loc)) return false;
    if (!ReadStr(p, len, pos, s.gmcat)) return false;
    return true;
}

static inline bool WriteExactHandle(HANDLE h, const void* data, DWORD bytes) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    DWORD done = 0;
    while (done < bytes) {
        DWORD wr = 0;
        if (!WriteFile(h, ptr + done, bytes - done, &wr, nullptr) || wr == 0) return false;
        done += wr;
    }
    return true;
}

static inline bool ReadExactHandle(HANDLE h, void* data, DWORD bytes) {
    uint8_t* ptr = static_cast<uint8_t*>(data);
    DWORD done = 0;
    while (done < bytes) {
        DWORD rd = 0;
        if (!ReadFile(h, ptr + done, bytes - done, &rd, nullptr) || rd == 0) return false;
        done += rd;
    }
    return true;
}

} // namespace sbt
