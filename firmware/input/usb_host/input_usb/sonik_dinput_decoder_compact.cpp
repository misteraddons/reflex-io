#include "sonik_dinput_decoder.h"

#include <cstring>

namespace {

constexpr uint8_t N = 0xFF;
constexpr uint8_t S(uint8_t byte, uint8_t bit) { return byte * 8u + bit; }

enum Button : uint8_t {
  BA, BB, BX, BY, BL1, BR1, BL2, BR2, BL3, BR3, BSELECT, BSTART,
  BHOME, BCAPTURE, BUTTON_COUNT,
};

enum ProfileId : uint8_t {
  POKKEN, FUSION, HORI_PS3, HORI_FC4, HORI_MINI3, HORI_RAP,
  M30, NEOGEO, PRO2, MICRO, N30, MD_MOD, N64_MOD, ASTRO, IBUFFALO,
  NEOGEO_ASP, F101, SATURN_ADAPTER, WIIU_ADAPTER, MANTA_SATURN,
  STADIA, ZEEBO, ZEEBO_ZP150, GULIKIT, PANTHERA, WINGMAN,
};

enum : uint8_t {
  CFG_DUAL = 1u << 0,
  CFG_FACE6 = 1u << 1,
  CFG_HOME = 1u << 2,
  CFG_ANALOG_TRIGGERS = 1u << 3,
  CFG_ANALOG_MAIN = 1u << 4,
  CFG_TRIGGER_THRESHOLD = 1u << 5,
};

enum : uint8_t { DPAD_HAT = 1, DPAD_AXES = 2 };

struct __attribute__((packed)) Identity {
  uint16_t vid;
  uint16_t pid;
  uint8_t profile;
};

struct __attribute__((packed)) Profile {
  uint8_t min_len;
  uint8_t report_id;
  uint8_t config;
  uint8_t dpad_kind;
  uint8_t dpad_a;
  uint8_t dpad_b;
  uint8_t axes[4];
  uint8_t triggers[2];
  uint8_t buttons[BUTTON_COUNT];
};

#define BT(a,b,x,y,l1,r1,l2,r2,l3,r3,se,st,ho,ca) \
  {a,b,x,y,l1,r1,l2,r2,l3,r3,se,st,ho,ca}
#define AX(a,b,c,d) {a,b,c,d}
#define TR(a,b) {a,b}

constexpr Profile kProfiles[] = {
  {7,N,CFG_DUAL|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,4),S(0,5),S(0,6),S(0,7),S(1,2),S(1,3),S(1,0),S(1,1),S(1,4),S(1,5))},
  {7,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,5),S(0,7),S(0,4),S(0,6),N,N,S(1,0),S(1,1),S(1,4),S(1,5))},
  {7,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,4),S(0,5),S(0,6),S(0,7),S(1,2),S(1,3),S(1,0),S(1,1),S(1,4),N)},
  {7,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,5),S(0,7),S(1,2),S(0,4),S(1,3),S(0,6),S(1,0),S(1,1),S(1,4),N)},
  {19,N,CFG_DUAL|CFG_HOME|CFG_ANALOG_TRIGGERS|CFG_ANALOG_MAIN,DPAD_HAT,2,N,AX(3,4,5,6),TR(17,18),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,4),S(0,5),S(0,6),S(0,7),S(1,2),S(1,3),S(1,0),S(1,1),S(1,4),N)},
  {7,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,5),S(0,7),S(0,4),S(0,6),N,N,S(1,0),S(1,1),S(1,4),N)},
  {3,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(N,N,N,N),TR(N,N),BT(S(0,0),S(0,1),S(0,3),S(0,4),S(0,6),S(0,7),S(1,0),S(1,1),N,N,S(1,2),S(1,3),S(0,2),N)},
  {3,N,0,DPAD_HAT,2,N,AX(N,N,N,N),TR(N,N),BT(S(0,0),S(0,1),S(0,3),S(0,4),S(0,6),S(0,7),N,N,N,N,S(1,2),S(1,3),N,N)},
  {10,3,CFG_DUAL|CFG_HOME|CFG_ANALOG_TRIGGERS,DPAD_HAT,1,N,AX(2,3,4,5),TR(7,6),BT(S(8,1),S(8,0),S(8,4),S(8,3),S(8,6),S(8,7),S(9,0),S(9,1),S(9,5),S(9,6),S(9,2),S(9,3),S(9,4),N)},
  {6,1,CFG_HOME,DPAD_AXES,4,5,AX(N,N,N,N),TR(N,N),BT(S(1,1),S(1,0),S(1,4),S(1,3),S(1,6),S(1,7),S(2,0),S(2,1),N,N,S(2,2),S(2,3),S(2,4),N)},
  {6,N,0,DPAD_AXES,0,1,AX(N,N,N,N),TR(N,N),BT(S(4,5),S(4,4),S(5,0),S(4,7),S(5,2),S(5,3),N,N,N,N,S(5,6),S(5,7),N,N)},
  {5,N,CFG_FACE6,DPAD_AXES,3,4,AX(N,N,N,N),TR(N,N),BT(S(0,1),S(0,0),S(0,4),S(0,3),S(0,6),S(0,7),N,N,N,N,S(1,2),S(1,3),N,N)},
  {7,N,CFG_DUAL|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,0),S(0,1),N,N,S(0,6),S(0,7),S(1,0),S(1,1),N,N,N,S(1,3),S(1,4),N)},
  {8,1,CFG_FACE6,DPAD_AXES,3,4,AX(N,N,N,N),TR(N,N),BT(S(5,6),S(5,5),S(5,7),S(5,4),S(6,0),S(6,1),N,N,N,N,S(6,4),S(6,5),N,N)},
  {3,N,0,DPAD_AXES,0,1,AX(N,N,N,N),TR(N,N),BT(S(2,1),S(2,0),S(2,3),S(2,2),S(2,4),S(2,5),N,N,N,N,S(2,6),S(2,7),N,N)},
  {3,N,CFG_FACE6,DPAD_HAT,2,N,AX(N,N,N,N),TR(N,N),BT(S(0,0),S(0,1),S(0,3),S(0,4),S(0,5),S(0,2),S(0,6),S(0,7),N,N,S(1,2),S(1,3),N,N)},
  {3,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(N,N,N,N),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,5),S(0,6),S(0,4),S(0,7),N,N,S(1,0),S(1,1),S(1,4),N)},
  {8,1,CFG_FACE6,DPAD_HAT,5,N,AX(N,N,N,N),TR(N,N),BT(S(5,4),S(5,5),S(5,7),S(6,0),S(6,2),S(5,6),S(6,1),S(6,3),N,N,N,S(6,5),N,N)},
  {7,N,CFG_DUAL|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,4),S(0,5),S(0,6),S(0,7),S(1,2),S(1,3),S(1,0),S(1,1),S(1,4),N)},
  {7,N,CFG_FACE6,DPAD_AXES,0,1,AX(N,N,N,N),TR(N,N),BT(S(6,0),S(5,6),S(6,4),S(5,7),S(5,4),S(5,5),S(6,2),S(6,3),N,N,N,S(6,5),N,N)},
  {10,3,CFG_DUAL|CFG_HOME|CFG_ANALOG_TRIGGERS,DPAD_HAT,1,N,AX(4,5,6,7),TR(8,9),BT(S(3,6),S(3,5),S(3,4),S(3,3),S(3,2),S(3,1),S(2,2),S(2,3),S(3,0),S(2,7),S(2,6),S(2,5),S(2,4),S(2,0))},
  {6,N,CFG_DUAL,DPAD_HAT,4,N,AX(0,1,2,3),TR(N,N),BT(S(4,4),S(4,7),S(4,5),S(4,6),S(5,2),S(5,0),N,N,S(5,6),S(5,7),N,S(5,5),N,N)},
  {6,N,CFG_DUAL,DPAD_HAT,4,N,AX(0,1,3,2),TR(N,N),BT(S(4,4),S(4,7),S(4,5),S(4,6),S(5,2),S(5,0),N,N,S(5,6),S(5,7),N,S(5,5),N,N)},
  {9,N,CFG_DUAL|CFG_HOME|CFG_ANALOG_TRIGGERS|CFG_TRIGGER_THRESHOLD,DPAD_HAT,2,N,AX(3,4,5,6),TR(8,7),BT(S(0,0),S(0,1),S(0,3),S(0,4),S(0,6),S(0,7),N,N,S(1,5),S(1,6),S(1,2),S(1,3),S(1,7),N)},
  {7,N,CFG_FACE6|CFG_HOME,DPAD_HAT,2,N,AX(3,4,5,6),TR(N,N),BT(S(0,1),S(0,2),S(0,0),S(0,3),S(0,5),S(0,7),S(0,4),S(0,6),S(1,2),S(1,3),S(1,0),S(1,1),S(1,4),N)},
  {11,1,CFG_DUAL|CFG_HOME|CFG_ANALOG_TRIGGERS|CFG_TRIGGER_THRESHOLD,DPAD_HAT,5,N,AX(1,2,3,4),TR(9,10),BT(S(5,5),S(5,6),S(5,4),S(5,7),S(6,0),S(6,1),N,N,N,N,S(7,5),S(7,1),S(7,4),N)},
};

constexpr Identity kIdentities[] = {
  {0x0F0D,0x0092,POKKEN},{0x20D6,0xA711,POKKEN},{0x20D6,0xA713,POKKEN},{0x20D6,0xA715,FUSION},
  {0x0F0D,0x0085,HORI_PS3},{0x0F0D,0x005F,HORI_FC4},{0x0F0D,0x004D,HORI_MINI3},{0x0F0D,0x0022,HORI_RAP},
  {0x2DC8,0x5006,M30},{0x2DC8,0x9025,NEOGEO},{0x2DC8,0x6006,PRO2},{0x2DC8,0x3012,PRO2},
  {0x2DC8,0x9020,MICRO},{0x2DC8,0xAB12,N30},{0x2DC8,0x5001,MD_MOD},{0x2DC8,0x2869,N64_MOD},
  {0x0CA3,0x0025,ASTRO},{0x0CA3,0x0027,ASTRO},{0x0CA3,0x0028,ASTRO},{0x0583,0x2060,IBUFFALO},{0x20BC,0x5501,NEOGEO_ASP},{0x2F24,0x0037,F101},
  {0x0E8F,0x0037,SATURN_ADAPTER},{0x0079,0x1848,WIIU_ADAPTER},{0x081F,0xE401,MANTA_SATURN},
  {0x18D1,0x9400,STADIA},{0x1EAA,0x0135,ZEEBO},{0x1A5C,0x3033,ZEEBO_ZP150},{0x0079,0x181C,GULIKIT},
  {0x1532,0x0402,PANTHERA},{0x0C12,0x0EFA,WINGMAN},
};

// OLED IDs mirror the MODERN2USB controller test matrix. Keep this parallel to
// kIdentities so decoder profiles remain packed and do not gain pointer-sized
// storage on the RP2040.
constexpr const char* kIdentityDisplayNames[] = {
  "H Pokken T", "PA Link", "PA Mario", "PA Fusion",
  "Hori FC PS3", "Hori FC 4", "Hori Pad 3", "Hori RAPV3",
  "8BD M30-D", "8BD Neo-Geo", "8BD Pro 2", "8BD U2.4-D",
  "8BD Micro", "8BD N30", "8BD MD", "8BD N64",
  "Gen Mini 3", "Astro Mini", "Astro Mini", "iBuff SNES", "NG Stick", "MF F101",
  "MF Saturn", "MF WiiU Pro", "MantaMMB12", "Stadia",
  "Zeebo", "ZB ZP-150", "GK KK2P-A", "RZ Panthera", "BK Wing FGC",
};

static_assert(sizeof(kIdentityDisplayNames) / sizeof(kIdentityDisplayNames[0]) ==
                  sizeof(kIdentities) / sizeof(kIdentities[0]),
              "Every exact DInput identity needs an OLED ID");

const Profile* lookup(uint16_t vid, uint16_t pid) {
  for (const Identity& id : kIdentities) {
    if (id.vid == vid && id.pid == pid) return &kProfiles[id.profile];
  }
  return nullptr;
}

void setHat(usb_input_report_t& out, uint8_t value) {
  value &= 0x0F;
  out.PAD_U = value == 0 || value == 1 || value == 7;
  out.PAD_R = value == 1 || value == 2 || value == 3;
  out.PAD_D = value == 3 || value == 4 || value == 5;
  out.PAD_L = value == 5 || value == 6 || value == 7;
}

void setAxis(usb_analog_axis_t& axis, uint8_t value) {
  axis.value = static_cast<int16_t>(value) - 0x80;
  axis.precision = AXIS_8BITS;
}

void setAnalog(usb_analog_axis_t& axis, uint8_t value) {
  axis.value = value;
  axis.precision = AXIS_8BITS;
}

uint16_t readButtons(const Profile& p, const uint8_t* report) {
  uint16_t result = 0;
  for (uint8_t i = 0; i < BUTTON_COUNT; ++i) {
    const uint8_t selector = p.buttons[i];
    if (selector != N && (report[selector >> 3] & (1u << (selector & 7)))) result |= 1u << i;
  }
  return result;
}

void writeButtons(usb_input_report_t& o, uint16_t b) {
  o.A=b>>BA&1;o.B=b>>BB&1;o.X=b>>BX&1;o.Y=b>>BY&1;
  o.L1=b>>BL1&1;o.R1=b>>BR1&1;o.L2=b>>BL2&1;o.R2=b>>BR2&1;
  o.L3=b>>BL3&1;o.R3=b>>BR3&1;o.SELECT=b>>BSELECT&1;o.START=b>>BSTART&1;
  o.HOME=b>>BHOME&1;o.CAPTURE=b>>BCAPTURE&1;
}

}  // namespace

bool inputusb_is_sonik_dinput_device(uint16_t vid, uint16_t pid) {
  return lookup(vid, pid) != nullptr;
}

const char* inputusb_sonik_dinput_device_name(uint16_t vid, uint16_t pid) {
  for (size_t index = 0;
       index < sizeof(kIdentities) / sizeof(kIdentities[0]); ++index) {
    if (kIdentities[index].vid == vid && kIdentities[index].pid == pid) {
      return kIdentityDisplayNames[index];
    }
  }
  return nullptr;
}

bool inputusb_decode_sonik_dinput_report(uint16_t vid, uint16_t pid,
                                         const uint8_t* report, uint16_t len,
                                         usb_input_report_t* out) {
  const Profile* p = lookup(vid, pid);
  if (!p || !report || !out || len < p->min_len || (p->report_id != N && report[0] != p->report_id)) return false;
  memset(out, 0, sizeof(*out));
  out->CONFIG.DEVICE_TYPE = p->config & CFG_DUAL ? DEVICE_TYPE_DUALSTICK : DEVICE_TYPE_DIGITAL;
  out->CONFIG.FACE_BUTTONS_LAYOUT = p->config & CFG_FACE6 ? 2 : 1;
  out->CONFIG.HAS_BTN_HOME = (p->config & CFG_HOME) != 0;
  out->CONFIG.HAS_ANALOG_TRIGGERS = (p->config & CFG_ANALOG_TRIGGERS) != 0;
  if (p->dpad_kind == DPAD_HAT) setHat(*out, report[p->dpad_a]);
  else {
    out->PAD_L=report[p->dpad_a]==0;out->PAD_R=report[p->dpad_a]==0xFF;
    out->PAD_U=report[p->dpad_b]==0;out->PAD_D=report[p->dpad_b]==0xFF;
  }
  usb_analog_axis_t* axes[] = {&out->LX,&out->LY,&out->RX,&out->RY};
  for (uint8_t i=0;i<4;++i) if (p->axes[i]!=N) setAxis(*axes[i],report[p->axes[i]]);
  if (p->triggers[0]!=N) setAnalog(out->ANALOG_L2,report[p->triggers[0]]);
  if (p->triggers[1]!=N) setAnalog(out->ANALOG_R2,report[p->triggers[1]]);
  writeButtons(*out, readButtons(*p, report));
  if (p->config & CFG_TRIGGER_THRESHOLD) {
    out->L2 = report[p->triggers[0]] > 128; out->R2 = report[p->triggers[1]] > 128;
  }
  if (p->config & CFG_ANALOG_MAIN) {
    out->ANALOG_PAD_R=report[7];out->ANALOG_PAD_L=report[8];
    out->ANALOG_PAD_U=report[9];out->ANALOG_PAD_D=report[10];
    out->ANALOG_Y=report[11];out->ANALOG_B=report[12];out->ANALOG_A=report[13];out->ANALOG_X=report[14];
    out->ANALOG_L1=report[15];out->ANALOG_R1=report[16];
  }
  return true;
}
