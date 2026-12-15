#pragma once

#include <Arduino.h>
#include "protocol/RustEntropy.h"
#include "protocol/RustStampWork.h"

// Board stamp timing (built only with RATSPEAK_STAMP_BENCH): each round makes an Offline
// Inbox stamp at 22.5 in software, the same on the SHA engine, and a Link-request key at
// 12.5, one at a time on the shared stamp worker, logging one JSON line per result.
class StampBench {
public:
    static constexpr uint16_t InboxCostFp = 5760, LinkCostFp = 3200;
    bool start(uint8_t rounds, uint64_t now) {
        if (busy() || !rounds) return false;
        _rounds = rounds; _round = 0; _step = Step::InboxSoftware; _work.reset();
        Serial.printf("[STAMP-BENCH] {\"start\":true,\"rounds\":%u}\n", unsigned(rounds));
        return next(now);
    }
    bool busy() const { return _step != Step::Idle; }
    void poll(uint64_t now) {
        if (!busy()) return;
        _work.poll(now);
        if (_work.busy()) return;
        const auto& progress = _work.progress();
        const bool done = _work.state() == RustStampWork::State::Complete;
        const uint64_t ms = _work.elapsedMs() ? _work.elapsedMs() : 1;
        Serial.printf("[STAMP-BENCH] {\"round\":%u,\"kind\":\"%s\",\"cost\":%u.%02u,\"sha\":\"%s\",\"result\":\"%s\","
                      "\"attempts\":%llu,\"elapsed_ms\":%llu,\"rate\":%llu,\"slice_us\":%lu}\n",
                      unsigned(_round + 1), _step == Step::Link ? "link" : "inbox", unsigned(_work.costFp() / 256),
                      unsigned((_work.costFp() % 256) * 100 / 256), _work.usedHardware() ? "hw" : "sw",
                      done ? "complete" : "failed", (unsigned long long)progress.attempts,
                      (unsigned long long)_work.elapsedMs(), (unsigned long long)(progress.attempts * 1000 / ms),
                      (unsigned long)_work.maxSliceUs());
        _work.reset();
        _step = _step == Step::InboxSoftware ? Step::InboxHardware :
                _step == Step::InboxHardware ? Step::Link : Step::InboxSoftware;
        if (_step == Step::InboxSoftware && ++_round >= _rounds) {
            _step = Step::Idle;
            Serial.println("[STAMP-BENCH] {\"done\":true}");
            return;
        }
        next(now);
    }
private:
    enum class Step : uint8_t { Idle, InboxSoftware, InboxHardware, Link };
    bool next(uint64_t now) {
        uint8_t material[32], seed[32];
        RustEntropy::fill(material, sizeof material);
        const bool started = _step == Step::Link
            ? (RustEntropy::fill(seed, sizeof seed), _work.startLink(material, seed, LinkCostFp, now))
            : _work.startMessage(material, 1, InboxCostFp, now, _step == Step::InboxHardware);
        if (!started) {
            Serial.println("[STAMP-BENCH] {\"error\":\"worker unavailable\"}");
            _step = Step::Idle;
        }
        return started;
    }
    RustStampWork _work;
    Step _step = Step::Idle;
    uint8_t _round = 0, _rounds = 0;
};
