#include "mayflash_s5_protocol.h"
#include <string.h>
extern "C" {
#include "../../src/libxsm3/excrypt_des.h"
}
namespace mayflash_s5 {
namespace { constexpr uint8_t kUnlockKey[16] = {0x5C,0x28,0xE3,0x05,0x97,0xC5,0xAD,0x04,0x9E,0x5D,0x19,0xC3,0x25,0x40,0x5B,0x9D}; }
bool matchesVidPid(uint16_t vid, uint16_t pid) { return vid == kVid && pid == kPid; }
bool parseUnlockChallenge(const uint8_t* report, size_t len, uint8_t nonce[16]) {
  if (!report || !nonce || len != 64 || report[7] != 0x08 || report[12] != 0x10) return false;
  memcpy(nonce, report + 13, 16); return true;
}
void encryptUnlockNonce(const uint8_t nonce[16], uint8_t encrypted[16]) {
  EXCRYPT_DES_STATE des; ExCryptDesKey(&des, kUnlockKey); ExCryptDesEcb(&des, nonce, encrypted, 1);
  ExCryptDesKey(&des, kUnlockKey + 8); ExCryptDesEcb(&des, nonce + 8, encrypted + 8, 1);
}
void buildUnlockResponse(const uint8_t encrypted[16], uint8_t response[48]) {
  memset(response, 0, 48); response[0]=kSetUnlockResponse; response[1]=0x08; response[3]=0x10; memcpy(response+4, encrypted, 16);
}
}
