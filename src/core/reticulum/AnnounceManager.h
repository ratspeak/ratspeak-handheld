#pragma once

#include "config/Config.h"
#include "util/Bytes.h"
#include "util/PsramAllocator.h"
#include "storage/MirrorWriteState.h"
#include <dirent.h>
#include <functional>
#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <array>
#include <cstring>

class SDStore;
class FlashStore;
class LoRaInterface;

// Flat 16-byte hash with the slice of the rs::Bytes surface callers use.
struct PeerHash {
    uint8_t bytes[16] = {};
    const uint8_t* data() const { return bytes; }
    static constexpr size_t size() { return sizeof(bytes); }
    bool empty() const { for (uint8_t b : bytes) if (b) return false; return true; }
    std::string toHex() const { char text[33]; hex(text); return std::string(text, 32); }
    void hex(char (&out)[33]) const {
        static constexpr char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < 16; ++i) { out[2*i] = digits[bytes[i] >> 4]; out[2*i+1] = digits[bytes[i] & 15]; }
        out[32] = 0;
    }
    // Exactly 32 hex digits, else all zero.
    bool assignHex(std::string_view text) {
        const auto nibble = [](char c) -> int {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                   c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        };
        uint8_t parsed[16];
        if (text.size() != 32) { *this = {}; return false; }
        for (size_t i = 0; i < 16; ++i) {
            const int high = nibble(text[2*i]), low = nibble(text[2*i+1]);
            if (high < 0 || low < 0) { *this = {}; return false; }
            parsed[i] = uint8_t(high << 4 | low);
        }
        memcpy(bytes, parsed, 16); return true;
    }
    void assign(const uint8_t source[16]) { memcpy(bytes, source, 16); }
    bool operator==(const PeerHash& other) const { return !memcmp(bytes, other.bytes, 16); }
    bool operator!=(const PeerHash& other) const { return !(*this == other); }
};

// Sanitized display name: 32 bytes plus one trailing UTF-8 sequence, NUL-terminated.
struct PeerName {
    static constexpr size_t Capacity = 36;
    char text[Capacity] = {};
    const char* c_str() const { return text; }
    const char* data() const { return text; }
    size_t size() const { return strnlen(text, Capacity - 1); }
    bool empty() const { return !text[0]; }
    std::string_view view() const { return {text, size()}; }
    PeerName& operator=(std::string_view value) {
        size_t length = std::min(value.size(), Capacity - 1);
        // Never split a UTF-8 sequence when an oversized value is truncated.
        if (length < value.size()) while (length && (uint8_t(value[length]) & 0xC0) == 0x80) --length;
        memcpy(text, value.data(), length); text[length] = 0;
        return *this;
    }
    bool operator==(std::string_view other) const { return view() == other; }
    bool operator!=(std::string_view other) const { return view() != other; }
};

struct DiscoveredNode {
    PeerHash hash;
    PeerHash identity;  // all zero until an announce binds it
    PeerName name;
    int rssi = 0;
    float snr = 0;
    uint8_t hops = 0;
    unsigned long lastSeen = 0;
    bool saved = false;
};
using NodeList = handheld::PsramVector<DiscoveredNode>;

// Remembered only for saved contacts and conversation peers (keep bits);
// keep == 0 marks an unverified legacy entry held until a complete boot.
struct CachedPeerName {
    enum Keep : uint8_t { Contact = 1, Conversation = 2 };
    PeerHash hash;
    PeerName name;
    uint8_t keep = 0;
};
using NameCache = handheld::PsramVector<CachedPeerName>;  // sorted by hash

class AnnounceManager {
public:
    AnnounceManager(const char* aspectFilter = nullptr);
    virtual ~AnnounceManager();

    // Announce bridge (D13, sole ingest path since micro retirement 2026-08-13):
    // the FFI validates signature + binding; this applies the contact/name-cache/
    // rate-limit policy from raw event fields. KeyMap continuity is enforced by
    // ProtocolRuntime before this is called.
    void receivedAnnounceEvent(const uint8_t destHash[16], const uint8_t identityHash[16],
                               const uint8_t* appData, size_t appLen, int rssi, float snr,
                               uint8_t hops);

    void setStorage(SDStore* sd, FlashStore* flash);
    void setLoRaInterface(LoRaInterface* li) { _loraIf = li; }
    void setLocalDestHash(const rs::Bytes& hash) { _localDestHash = hash; }
    bool saveContacts();
    bool flushPending();
    void loadContacts();
    bool deleteContact(int nodeIdx);
    // Hash-addressed contact ops: safe across node-table compaction (UI must not hold indices)
    bool deleteContactByHex(const std::string& hexHash);
    bool setContactName(const std::string& hexHash, const std::string& name);
    void loop();  // Call from main loop — handles deferred saves

    // Names of contacts and conversation peers survive reboots; live peers
    // carry their own. Call loadContacts() first. `complete` means the list
    // holds every stored conversation, so other remembered names may be pruned.
    std::string lookupName(std::string_view hexHash) const;
    bool saveNameCache();
    void loadNameCache(const std::array<uint8_t, 16>* conversations = nullptr, size_t count = 0, bool complete = false);
    void conversationChanged(const uint8_t peer[16], bool present);
    static void conversationHook(void* self, const uint8_t peer[16], bool present) {
        static_cast<AnnounceManager*>(self)->conversationChanged(peer, present);
    }

    const NodeList& nodes() const { return _nodes; }
    int nodeCount() const { return _nodes.size(); }
    int nodesOnlineSince(unsigned long maxAgeMs) const;
    const DiscoveredNode* findNode(const rs::Bytes& hash) const;
    const DiscoveredNode* findNodeByHex(std::string_view hexHash) const;
    bool addManualContact(const std::string& hexHash, const std::string& name);
    // Save/unsave a discovered node as contact by hex hash (ui/lite callbacks)
    bool saveNode(const std::string& hexHash);
    void unsaveNode(const std::string& hexHash);
    void evictStale(unsigned long maxAgeMs = 3600000);
    void clearTransientNodes();
    void clearAll();

private:
    bool saveContact(const DiscoveredNode& node);
    bool removeContact(const std::string& hexHash);
    bool commitContact(const std::string& hexHash, const String& json);
    void flushContactMirrors();
    void closeContactMirrorDirectory();
    bool mirrorContact(const char* filename);
    const CachedPeerName* cachedName(const uint8_t hash[16]) const;
    CachedPeerName* cachedName(const uint8_t hash[16]);
    CachedPeerName* keepName(const uint8_t hash[16], uint8_t reason);
    void releaseName(const uint8_t hash[16], uint8_t reason);
    void setCachedName(CachedPeerName& entry, std::string_view name);
    void rememberContact(const DiscoveredNode& node);
    int findNodeIndex(const uint8_t* hash, size_t length) const;
    int findNodeIndexHex(std::string_view hash) const;

    NodeList _nodes;
    SDStore* _sd = nullptr;
    FlashStore* _flash = nullptr;
    LoRaInterface* _loraIf = nullptr;
    rs::Bytes _localDestHash;
    bool _contactsDirty = false;
    // The canonical directory is the retry ledger, including contacts outside
    // the in-memory node limit and deletion markers. No filename backlog.
    DIR* _contactMirrorDirectory = nullptr;
    bool _contactMirrorsPending = false;
    bool _contactMirrorRetry = false;
    bool _contactMirrorWaiting = false;
    unsigned long _lastContactMirrorAttempt = 0;
    MirrorWriteState _nameCacheWrites;
    bool _nameCachePersistenceBlocked = false;
    unsigned long _lastContactSave = 0;
    unsigned long _lastNameCacheSave = 0;
    NameCache _names;
    unsigned long _globalAnnounceWindowStart = 0;
    unsigned int _globalAnnounceCount = 0;
    static constexpr unsigned int MAX_GLOBAL_ANNOUNCES_PER_SEC = ANNOUNCE_MAX_GLOBAL_PER_SEC;
    static constexpr int MAX_NODES = ANNOUNCE_MAX_NODES;
    static constexpr int MAX_NAME_CACHE = ANNOUNCE_MAX_NAME_CACHE;
    static constexpr unsigned long CONTACT_SAVE_INTERVAL_MS = 30000;
    static constexpr unsigned long ANNOUNCE_MIN_INTERVAL_MS = 200;  // Rate-limit announce processing

};
