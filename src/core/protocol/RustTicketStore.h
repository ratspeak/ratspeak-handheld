#pragma once

#include <cmath>
#include <cstdio>
#include <cstring>
#include "ratspeak_protocol.h"
#include "storage/FlashStore.h"
#include "storage/StorageLease.h"

// Tickets belong to the local identity that received them and to the peer
// whose signed message offered them. Only absolute expiry survives a reboot.
class RustTicketStore {
public:
    void begin(FlashStore* flash, const char* identity) {
        for (auto& entry : _entries) entry = {};
        _flash = flash;
        _dirty = false;
        _flushAt = _loadAt = 0;
        _loaded = !flash || !identity;
        if (!_loaded) snprintf(_path, sizeof _path, "/transport/tickets_%s.bin", identity);
        load();
    }

    void learn(const rs_handheld_media_view_t& view, bool direct, uint64_t now, uint64_t wall) {
        constexpr double MaxEpoch = 253402300799.0;
        if (!(view.ticket_expires > double(wall)) || view.ticket_expires > MaxEpoch || !_loaded) return;
        const auto expires = uint64_t(view.ticket_expires);
        Entry* slot = &_entries[0];
        for (auto& entry : _entries) {
            if (entry.expires && !memcmp(entry.peer, view.message.source_hash, 16)) {
                if (entry.expires >= expires) return;
                slot = &entry;
                break;
            }
            if (entry.expires < slot->expires) slot = &entry;
        }
        *slot = {};
        slot->expires = expires;
        memcpy(slot->peer, view.message.source_hash, 16);
        memcpy(slot->token, view.ticket, 16);
        const double remaining = view.ticket_expires - view.message.timestamp;
        if (!wall && direct && view.message.timestamp > 0 && remaining > Margin && remaining <= 21 * 86400)
            slot->untilMs = now + uint64_t((remaining - Margin) * 1000);
        _dirty = true;
        if (!_flushAt) _flushAt = now + SaveInterval;
    }

    const uint8_t* recall(const uint8_t peer[16], uint64_t now, uint64_t wall) const {
        for (const auto& entry : _entries) {
            if (!entry.expires || memcmp(entry.peer, peer, 16)) continue;
            if (wall ? entry.expires >= wall + Margin : entry.untilMs && now < entry.untilMs)
                return entry.token;
        }
        return nullptr;
    }

    void flush(uint64_t now, bool force = false) {
        if (!_loaded) {
            if (!force && now < _loadAt) return;
            _loadAt = now + 5000;
            if (!load()) return;
        }
        if (!_flash || !_dirty || (!force && now < _flushAt)) return;
        _flushAt = now + SaveInterval;
        handheld::storage::StorageLease lease;
        if (!lease.held()) return;
        uint8_t bytes[BlobMax] = {'R', 'S', 'T', '1', 0};
        size_t length = 5;
        for (const auto& entry : _entries) {
            if (!entry.expires) continue;
            memcpy(bytes + length, entry.peer, 16);
            memcpy(bytes + length + 16, entry.token, 16);
            for (unsigned i = 0; i < 8; ++i) bytes[length + 32 + i] = uint8_t(entry.expires >> (8 * i));
            length += Row;
            ++bytes[4];
        }
        const uint32_t sum = checksum(bytes, length);
        for (unsigned i = 0; i < 4; ++i) bytes[length + i] = uint8_t(sum >> (8 * i));
        if (_flash->writeAtomic(_path, bytes, length + 4)) {
            _dirty = false;
            _flushAt = 0;
        }
    }
private:
#ifdef RSCARDPUTER
    static constexpr size_t Capacity = 16;
#else
    static constexpr size_t Capacity = 32;
#endif
    static constexpr uint64_t Margin = 6 * 3600, SaveInterval = 60000;
    static constexpr size_t Row = 40, BlobMax = 5 + Capacity * Row + 4;
    struct Entry {
        uint8_t peer[16]{}, token[16]{};
        uint64_t expires = 0, untilMs = 0;
    } _entries[Capacity];
    FlashStore* _flash = nullptr;
    char _path[64]{};
    uint64_t _flushAt = 0, _loadAt = 0;
    bool _loaded = true, _dirty = false;

    static uint32_t checksum(const uint8_t* bytes, size_t length) {
        uint32_t hash = 2166136261u;
        while (length--) hash = (hash ^ *bytes++) * 16777619u;
        return hash;
    }
    bool load() {
        if (_loaded) return true;
        handheld::storage::StorageLease lease;
        if (!lease.held()) return false;
        if (!_flash->exists(_path)) { _loaded = true; return true; }
        uint8_t bytes[BlobMax]; size_t length = 0;
        if (!_flash->readFileFully(_path, bytes, sizeof bytes, length)) return false;
        _loaded = true;
        if (length < 9 || memcmp(bytes, "RST1", 4) || bytes[4] > Capacity ||
            length != 9 + size_t(bytes[4]) * Row) return true;
        uint32_t sum = 0;
        for (unsigned i = 0; i < 4; ++i) sum |= uint32_t(bytes[length - 4 + i]) << (8 * i);
        if (sum != checksum(bytes, length - 4)) return true;
        for (size_t index = 0; index < bytes[4]; ++index) {
            const auto* input = bytes + 5 + index * Row;
            auto& entry = _entries[index];
            memcpy(entry.peer, input, 16);
            memcpy(entry.token, input + 16, 16);
            for (unsigned i = 0; i < 8; ++i) entry.expires |= uint64_t(input[32 + i]) << (8 * i);
        }
        return true;
    }
};
