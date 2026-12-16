#pragma once

#include <Arduino.h>
#include "protocol/RustEntropy.h"
#include "protocol/RustStampWork.h"

// Board stamp timing (built only with RATSPEAK_STAMP_BENCH). Each round runs the selected
// variants one at a time on the stamp workers, logging one JSON line per result:
//   s  Offline Inbox stamp at 22.5, the Lite crates' software SHA-256 (flash) on core 0
//   i  the same with the firmware's software SHA-256 from internal RAM
//   h  the same on the SHA engine
//   d  both cores: the engine on core 0 and internal-RAM software on core 1 at idle priority,
//      first hit wins
//   k  Link-request key at 12.5, stepped keys hashed on the engine
//   l  the same hashed with the Lite crates' software SHA-256
//   e  SHA engine cycles alone: per 64-byte-message hash as the search does it, and per bare
//      block, without the search around it (runs inline for about a second)
//   p  path-request stamp at 15.8 stepped inline on this task as the transport steps it: on the
//      engine, then in the Lite crates' software; stack_free is this task's headroom
class StampBench {
public:
    static constexpr uint16_t InboxCostFp = 5760, LinkCostFp = 3200, PathCostFp = 4045;
    static constexpr const char* AllVariants = "sihdklep";
    // `variants` is a subset of "sihdklep" in any order; empty selects all.
    bool start(uint8_t rounds, const char* variants, uint64_t now) {
        if (busy() || !rounds) return false;
        _count = 0;
        for (const char* v = variants && *variants ? variants : AllVariants; *v && _count < sizeof _order; ++v)
            if (strchr(AllVariants, *v) && !memchr(_order, *v, _count)) _order[_count++] = *v;
        if (!_count) return false;
        _rounds = rounds; _round = 0; _index = 0;
        Serial.printf("[STAMP-BENCH] {\"start\":true,\"rounds\":%u,\"variants\":\"%.*s\"}\n", unsigned(rounds),
                      int(_count), _order);
        next(now);
        return true;
    }
    bool busy() const { return _active; }
    void poll(uint64_t now) {
        if (!_active) return;
        if (_path) { stepPath(now); return; }
        _work.poll(now);
        _other.poll(now);
        const bool dual = variant() == 'd';
        const bool done = _work.state() == RustStampWork::State::Complete ||
                          (dual && _other.state() == RustStampWork::State::Complete);
        if (!done && (_work.busy() || (dual && _other.busy()))) return;
        // First hit wins; the other search stops and its attempts still count.
        const uint32_t otherAttempts = dual ? (_other.busy() ? _other.attempts() : uint32_t(_other.progress().attempts)) : 0;
        const uint32_t mainAttempts = _work.busy() ? _work.attempts() : uint32_t(_work.progress().attempts);
        const uint64_t elapsed = now - _startedMs ? now - _startedMs : 1;
        const uint64_t attempts = uint64_t(mainAttempts) + otherAttempts;
        const bool link = variant() == 'k' || variant() == 'l';
        const uint16_t cost = link ? LinkCostFp : InboxCostFp;
        Serial.printf("[STAMP-BENCH] {\"round\":%u,\"variant\":\"%c\",\"kind\":\"%s\",\"cost\":%u.%02u,\"sha\":\"%s\","
                      "\"result\":\"%s\",\"attempts\":%llu,\"attempts_core1\":%lu,\"elapsed_ms\":%llu,\"rate\":%llu,"
                      "\"slice_us\":%lu,\"stack_free\":%s}\n",
                      unsigned(_round + 1), variant(), link ? "link" : "inbox", unsigned(cost / 256),
                      unsigned((cost % 256) * 100 / 256),
                      dual ? "hw+iram" : RustStampWork::hashName(_work.usedHash()), done ? "complete" : "failed",
                      (unsigned long long)attempts, (unsigned long)otherAttempts, (unsigned long long)elapsed,
                      (unsigned long long)(attempts * 1000 / elapsed), (unsigned long)_work.maxSliceUs(),
                      stackFree(link ? RustStampWork::Kind::Link : RustStampWork::Kind::Propagation).text);
        _work.reset(); _other.reset();
        if (advance()) next(now);
    }
private:
    bool startPath(uint64_t now, bool engine) {
        uint8_t material[90] = {}, seed[32];
        RustEntropy::fill(material, 32); RustEntropy::fill(seed, sizeof seed);
        _pathEngine = engine; _pathMaxUs = 0; _startedMs = now;
        return rs_handheld_network_stamp_create(2, material, PathCostFp, seed,
                                                engine ? RustStampWork::engineHash : nullptr, &_path) == RS_HANDHELD_OK;
    }
    void stepPath(uint64_t now) {
        rs_handheld_stamp_progress_t progress{};
        const uint32_t began = micros();
        if (_pathEngine) esp_sha_acquire_hardware();
        const auto status = rs_handheld_network_stamp_step(
            _path, _pathEngine ? RustStampWork::PathEngineAttempts : RustStampWork::PathSoftwareAttempts, nullptr,
            &progress);
        if (_pathEngine) esp_sha_release_hardware();
        const uint32_t took = micros() - began;
        if (took > _pathMaxUs) _pathMaxUs = took;
        const bool done = status == RS_HANDHELD_OK && progress.state == 2;
        if (status == RS_HANDHELD_OK && !done && now - _startedMs < PathGiveUpMs) return;
        const uint64_t elapsed = now - _startedMs ? now - _startedMs : 1;
        Serial.printf("[STAMP-BENCH] {\"round\":%u,\"variant\":\"p\",\"kind\":\"path\",\"cost\":15.80,\"sha\":\"%s\","
                      "\"result\":\"%s\",\"attempts\":%llu,\"elapsed_ms\":%llu,\"rate\":%llu,\"step_us\":%lu,"
                      "\"stack_free\":%lu}\n",
                      unsigned(_round + 1), _pathEngine ? "hw" : "sw", done ? "complete" : "failed",
                      (unsigned long long)progress.attempts, (unsigned long long)elapsed,
                      (unsigned long long)(progress.attempts * 1000 / elapsed), (unsigned long)_pathMaxUs,
                      (unsigned long)uxTaskGetStackHighWaterMark(nullptr));
        rs_handheld_network_stamp_destroy(_path); _path = nullptr;
        if (_pathEngine && startPath(now, false)) return;
        if (advance()) next(now);
    }
    struct StackText { char text[12]; };
    // Lowest free stamp-worker stack for a kind; null when that kind has not run since boot.
    static StackText stackFree(RustStampWork::Kind kind) {
        StackText out; const uint32_t free = RustStampWork::stackFree(kind);
        if (free == UINT32_MAX) snprintf(out.text, sizeof out.text, "null");
        else snprintf(out.text, sizeof out.text, "%lu", (unsigned long)free);
        return out;
    }
    char variant() const { return _order[_index]; }
    bool advance() {
        if (++_index == _count) {
            _index = 0;
            if (++_round >= _rounds) {
                _active = false;
                Serial.printf("[STAMP-BENCH] {\"done\":true,\"stack_free\":{\"message\":%s,\"destination\":%s,\"link\":%s},"
                              "\"stack\":%u}\n",
                              stackFree(RustStampWork::Kind::Propagation).text,
                              stackFree(RustStampWork::Kind::Destination).text,
                              stackFree(RustStampWork::Kind::Link).text,
                              unsigned(handheld::ResourceBudget::StampWorkerStack));
                return false;
            }
        }
        return true;
    }
    bool next(uint64_t now) {
        while (variant() == 'e') {
            uint32_t hash = 0, block = 0;
            RustStampWork::engineCycles(20000, hash, block);
            const uint32_t mhz = getCpuFrequencyMhz();
            Serial.printf("[STAMP-BENCH] {\"round\":%u,\"variant\":\"e\",\"cpu_mhz\":%lu,\"hash_cycles\":%lu,"
                          "\"block_cycles\":%lu,\"engine_hash_per_s\":%lu}\n",
                          unsigned(_round + 1), (unsigned long)mhz, (unsigned long)hash, (unsigned long)block,
                          (unsigned long)(hash ? uint64_t(mhz) * 1000000 / hash : 0));
            if (!advance()) return false;
        }
        uint8_t material[32], seed[32];
        RustEntropy::fill(material, sizeof material);
        bool started = false;
        using Hash = RustStampWork::Hash;
        switch (variant()) {
        case 's': started = _work.startMessage(material, 1, InboxCostFp, now, Hash::Lite); break;
        case 'i': started = _work.startMessage(material, 1, InboxCostFp, now, Hash::Internal); break;
        case 'h': started = _work.startMessage(material, 1, InboxCostFp, now, Hash::Engine); break;
        case 'd':
            started = _work.startMessage(material, 1, InboxCostFp, now, Hash::Engine) &&
                      _other.startMessage(material, 1, InboxCostFp, now, Hash::Internal, true);
            break;
        case 'k': case 'l':
            RustEntropy::fill(seed, sizeof seed);
            started = _work.startLink(material, seed, LinkCostFp, now, variant() == 'k' ? Hash::Engine : Hash::Lite);
            break;
        case 'p': started = startPath(now, true); break;
        }
        _active = started;
        _startedMs = now;
        if (!started) {
            _work.reset(); _other.reset();
            Serial.println("[STAMP-BENCH] {\"error\":\"worker unavailable\"}");
        }
        return started;
    }
    // A search past the path-request timeout still finishes, to time the tail; this bounds it.
    static constexpr uint64_t PathGiveUpMs = 120000;
    RustStampWork _work, _other;
    rs_handheld_network_stamp_t* _path = nullptr;
    uint32_t _pathMaxUs = 0;
    bool _pathEngine = false;
    uint64_t _startedMs = 0;
    char _order[8] = {};
    uint8_t _count = 0, _index = 0, _round = 0, _rounds = 0;
    bool _active = false;
};
