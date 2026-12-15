#include "protocol/RustVoiceEngine.h"

using namespace handheld::voice;

void RustVoiceEngine::begin(const Deps&) {}
void RustVoiceEngine::configure(const Settings&) {}
Code RustVoiceEngine::command(const Command&, uint32_t) { return Code::AudioUnavailable; }
void RustVoiceEngine::loop(uint32_t) {}
void RustVoiceEngine::stop() {}
bool RustVoiceEngine::drained() const { return true; }
void RustVoiceEngine::end() {}
bool RustVoiceEngine::voiceMediaEligible(RustLinkManager::Handle, uint32_t) const { return false; }
bool RustVoiceEngine::admitVoice(uint8_t, uint8_t) const { return false; }
void RustVoiceEngine::onVoiceLink(RustLinkManager::Handle, bool, uint8_t, uint8_t) {}
void RustVoiceEngine::onVoiceIdentity(RustLinkManager::Handle, const uint8_t[64]) {}
void RustVoiceEngine::onVoicePacket(RustLinkManager::Handle, const uint8_t*, size_t) {}
void RustVoiceEngine::onVoiceClosed(RustLinkManager::Handle) {}
void RustVoiceEngine::onVoiceTransmit(RustLinkManager::Handle, uint32_t, bool) {}
