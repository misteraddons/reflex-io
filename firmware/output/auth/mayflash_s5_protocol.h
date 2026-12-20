#pragma once
#include <stddef.h>
#include <stdint.h>
namespace mayflash_s5 {
constexpr uint16_t kVid = 0x054C, kPid = 0x0CE6;
constexpr uint8_t kGetUnlockChallenge = 0x01, kSetUnlockResponse = 0x02;
constexpr uint8_t kSetAuthPayload = 0xF0, kGetSignature = 0xF1, kGetSignatureState = 0xF2;
bool matchesVidPid(uint16_t vid, uint16_t pid);
bool parseUnlockChallenge(const uint8_t* report, size_t len, uint8_t nonce[16]);
void encryptUnlockNonce(const uint8_t nonce[16], uint8_t encrypted[16]);
void buildUnlockResponse(const uint8_t encrypted[16], uint8_t response[48]);
}
