#include "../../product_config.h"
#include "../../firmware_platform_config.h"

#include "dinput_mapping_wizard.h"
#include "dinput_direction_capture.h"
#include "../usb2db15/usb2db15_test_log.h"

#if defined(ADAPT_FEATURE_DINPUT_MAPPING_WIZARD)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "../../core/firmware_support.h"
#include "../../core/hid_mapping_profiles.h"
#include "../../core/mapping_export_store.h"
#include "../../input/usb_host/input_usb/input_usb.h"
#include "../../platform/buzzer.h"
#include "../../platform/display_runtime_state.h"
#include "../../menu/menu_bridge.h"
#include "../../menu/menu_idle_runtime.h"
#include "../../menu/menu_main_display_internal.h"
#include "../../menu/menu_pad_layouts.h"
#include "../../menu/menu_pad_layouts_internal.h"

namespace {

enum class WizardState : uint8_t {
  Idle,
  DatabaseQuickCheck,
  Layout,
  Controls,
  Directions,
  Axes,
  Buttons,
  Saved,
  Failed,
};

enum ButtonPrompt : uint8_t {
  BUTTON_PROMPT_UP,
  BUTTON_PROMPT_DOWN,
  BUTTON_PROMPT_LEFT,
  BUTTON_PROMPT_RIGHT,
  BUTTON_PROMPT_SOUTH,
  BUTTON_PROMPT_EAST,
  BUTTON_PROMPT_WEST,
  BUTTON_PROMPT_NORTH,
  BUTTON_PROMPT_C,
  BUTTON_PROMPT_Z,
  BUTTON_PROMPT_LEFT_SHOULDER,
  BUTTON_PROMPT_RIGHT_SHOULDER,
  BUTTON_PROMPT_LEFT_TRIGGER,
  BUTTON_PROMPT_RIGHT_TRIGGER,
  BUTTON_PROMPT_GL,
  BUTTON_PROMPT_GR,
  BUTTON_PROMPT_SELECT,
  BUTTON_PROMPT_START,
  BUTTON_PROMPT_LEFT_STICK,
  BUTTON_PROMPT_RIGHT_STICK,
  BUTTON_PROMPT_HOME,
  BUTTON_PROMPT_SHARE,
  BUTTON_PROMPT_COUNT,
};

struct PromptText {
  const char* line1;
  const char* line2;
};

const PromptText kButtonPrompt[BUTTON_PROMPT_COUNT] = {
    {"D-PAD", "UP"}, {"D-PAD", "DOWN"}, {"D-PAD", "LEFT"},
    {"D-PAD", "RIGHT"}, {"SOUTH", "A"}, {"EAST", "B"},
    {"WEST", "X"}, {"NORTH", "Y"}, {"FACE", "C"},
    {"FACE", "Z"}, {"LEFT", "SHOULDER"}, {"RIGHT", "SHOULDER"},
    {"LEFT", "TRIGGER"}, {"RIGHT", "TRIGGER"}, {"LEFT", "GL"},
    {"RIGHT", "GR"}, {"SELECT", "BACK"}, {"START", "OPTIONS"},
    {"LEFT", "STICK BTN"}, {"RIGHT", "STICK BTN"},
    {"GUIDE", "HOME"}, {"SHARE", "CAPTURE"}};

static_assert(sizeof(kButtonPrompt) / sizeof(kButtonPrompt[0]) ==
                  BUTTON_PROMPT_COUNT,
              "button prompt table must match ButtonPrompt");

const PromptText kAxisPrompt[HID_MAPPING_AXIS_COUNT] = {
    {"LEFT STICK", "RIGHT"}, {"LEFT STICK", "DOWN"},
    {"RIGHT STICK", "RIGHT"}, {"RIGHT STICK", "DOWN"},
    {"LEFT TRIG", "PRESS"}, {"RIGHT TRIG", "PRESS"}};

struct StyleChoice {
  uint8_t style;
  const char* label;
};

// Dual joystick is not offered: it teaches the same controls as four face
// buttons, and listing it suggested that the other choices leave out the
// sticks. Maps already saved with it, and built-in ones, still load.
const StyleChoice kStyleChoices[] = {
    {HID_MAPPING_LAYOUT_TWO_FACE, "2 face buttons"},
    {HID_MAPPING_LAYOUT_THREE_FACE, "3 face buttons"},
    {HID_MAPPING_LAYOUT_FOUR_FACE, "4 face buttons"},
    {HID_MAPPING_LAYOUT_SIX_FACE, "6 face buttons"},
    {HID_MAPPING_LAYOUT_N64, "N64 style"},
    {HID_MAPPING_LAYOUT_GAMECUBE, "GameCube style"},
    {HID_MAPPING_LAYOUT_VIRTUAL_BOY, "Virtual Boy"},
    {HID_MAPPING_LAYOUT_RACING_WHEEL, "Racing wheel"},
    {HID_MAPPING_LAYOUT_HOTAS, "HOTAS"},
    {HID_MAPPING_LAYOUT_OTHER, "Other"},
};
constexpr uint8_t kStyleChoiceCount =
    sizeof(kStyleChoices) / sizeof(kStyleChoices[0]);
constexpr uint8_t kStyleRows = 5;
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
// Arcade sticks: six faces plus digital L1/L2/R1/R2, so whichever buttons a
// stick puts HP/HK on are prompted; Mode skips any it lacks. A base profile
// may switch to analog triggers but never drops these defaults.
constexpr uint8_t kDefaultStyleChoiceIndex = 3;
constexpr uint8_t kDefaultControlsChoiceIndex = 2;
constexpr bool kBaseProfileSetsLayoutChoices = false;
// The saved profile is applied live, so the arcade session continues on the
// same connection (PLAY MODE, then the cabinet buttons) instead of restarting
// the adapter and asking for the controller again.
constexpr bool kRestartAfterSave = false;
// A cabinet has no Home or Share output, so neither is asked. FACE C/Z are
// asked only when the descriptor declares at least ten buttons (six faces
// plus L1/L2/R1/R2); a smaller stick teaches its extra buttons at the
// shoulder prompts.
constexpr uint8_t kMinimumButtonsForFaceCZ = 10;
#else
constexpr uint8_t kDefaultStyleChoiceIndex = 2;
constexpr uint8_t kDefaultControlsChoiceIndex = 0;
constexpr bool kBaseProfileSetsLayoutChoices = true;
constexpr bool kRestartAfterSave = true;
#endif

WizardState wizardState = WizardState::Idle;
uint8_t wizardDevice = 0;
uint8_t wizardStep = 0;
uint8_t buttonSources[HID_MAPPING_BUTTON_COUNT];
uint8_t dpadButtonSources[4];
uint8_t axisSources[HID_MAPPING_AXIS_COUNT];
uint8_t axisFlags[HID_MAPPING_AXIS_COUNT];
uint16_t axisCenters[HID_MAPPING_AXIS_COUNT];
int32_t axisBaseline[USB_HID_LEARNING_AXIS_COUNT];
// Where each axis sat before the first axis prompt, and which are known.
int32_t axisRest[USB_HID_LEARNING_AXIS_COUNT];
uint16_t axisRestKnown = 0;
uint32_t previousButtons = 0;
uint32_t stateStartedMs = 0;
uint32_t captureFlashUntilMs = 0;
uint32_t targetBlinkChangedAtMs = 0;
bool targetFillOn = true;
bool padTargetFillOn = true;
uint32_t visibleButtonPrompts = 0;
// Button prompts this teach captured a button for. Left steps back onto these;
// a source seeded from a base profile was never asked and is passed over.
uint32_t taughtButtonPrompts = 0;
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
// The button prompts this teach asks, set when its prompts are planned.
uint32_t askedButtonPrompts = 0;
#endif
bool buttonCaptureArmed = false;
uint8_t styleChoiceIndex = kDefaultStyleChoiceIndex;
bool hasShoulders = false;
uint8_t triggerType = 0;
bool hasGrips = false;
uint8_t controlsChoiceIndex = 0;
bool useAutomaticBase = false;
bool databaseCandidate = false;
bool databaseCandidateAccepted = false;
bool mappingHasBaseDpad = false;
// A descriptor that declares a hat proves nothing: cheap encoders declare one
// and never move it, wiring the d-pad to ordinary buttons instead. Only a
// direction the pad actually reports during the prompt proves it works.
bool semanticDpadProven = false;
HidMappingProfile baseProfile{};
bool baseProfileAvailable = false;
uint8_t quickCheckDpad = 0xFF;
uint8_t quickCheckFace = 0xFF;
// Per USB slot, the connection number of the pad whose setup was cancelled.
// Another pad in that slot has another number and is asked.
uint32_t dismissedConnections[MAX_USB_DEVICES] = {};
// The last save refused analog L2/R2 without a trigger-axis pair.
bool saveMissedTriggerAxes = false;

#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
constexpr bool kRequireManualDirections = true;
#else
constexpr bool kRequireManualDirections = false;
#endif
HidDirectionCapture directionCapture;

constexpr uint8_t kPadLeft = 66;
constexpr uint32_t kCaptureFlashMs = 180;
constexpr uint32_t kTargetBlinkMs = 250;

uint32_t promptBit(uint8_t prompt) {
  return prompt < 32 ? (1UL << prompt) : 0;
}

bool isDpadPrompt(uint8_t prompt) {
  return prompt <= BUTTON_PROMPT_RIGHT;
}

uint8_t dpadDirectionForPrompt(uint8_t prompt) {
  return hidDirectionForPrompt(prompt);
}

void clearMappingAssignments() {
  memset(buttonSources, HID_MAPPING_SOURCE_NONE, sizeof(buttonSources));
  memset(dpadButtonSources, HID_MAPPING_SOURCE_NONE,
         sizeof(dpadButtonSources));
  memset(axisSources, HID_MAPPING_SOURCE_NONE, sizeof(axisSources));
  memset(axisFlags, 0, sizeof(axisFlags));
  memset(axisCenters, 0, sizeof(axisCenters));
  memset(axisBaseline, 0, sizeof(axisBaseline));
  previousButtons = 0;
  wizardStep = 0;
  buttonCaptureArmed = false;
  captureFlashUntilMs = 0;
  targetBlinkChangedAtMs = 0;
  targetFillOn = true;
  visibleButtonPrompts = 0;
  taughtButtonPrompts = 0;
  mappingHasBaseDpad = false;
  semanticDpadProven = false;
  directionCapture.reset();
}

void applyControlsChoice();

void resetLearnedMapping() {
  clearMappingAssignments();
  styleChoiceIndex = kDefaultStyleChoiceIndex;
  hasShoulders = false;
  triggerType = 0;
  hasGrips = false;
  controlsChoiceIndex = kDefaultControlsChoiceIndex;
  if (kDefaultControlsChoiceIndex != 0) applyControlsChoice();
  useAutomaticBase = false;
  databaseCandidate = false;
  databaseCandidateAccepted = false;
  memset(&baseProfile, 0, sizeof(baseProfile));
  baseProfileAvailable = false;
  quickCheckDpad = 0xFF;
  quickCheckFace = 0xFF;
}

uint8_t selectedStyle() {
  return kStyleChoices[styleChoiceIndex].style;
}

bool selectedStyleUsesSixControls() {
  return hidMappingStyleUsesSixControls(selectedStyle());
}

uint8_t selectedFaceButtonCount() {
  return hidMappingStyleFaceButtonCount(selectedStyle());
}

bool faceButtonPromptSupported(uint8_t step) {
  const uint8_t count = selectedFaceButtonCount();
  switch (step) {
    case BUTTON_PROMPT_SOUTH:
    case BUTTON_PROMPT_WEST:
      return count >= 2;
    case BUTTON_PROMPT_EAST:
      return count >= 3;
    case BUTTON_PROMPT_NORTH:
      return count >= 4;
    case BUTTON_PROMPT_C:
    case BUTTON_PROMPT_Z:
      return count >= 6;
    default:
      return true;
  }
}

uint8_t classifiedLayout() {
  return static_cast<uint8_t>(
      selectedStyle() |
      (hasShoulders ? HID_MAPPING_LAYOUT_HAS_SHOULDERS : 0) |
      triggerType |
      (hasGrips ? HID_MAPPING_LAYOUT_HAS_GRIPS : 0));
}
void renderLines(const char* title, const char* line1, const char* line2,
                 const char* line3, const char* line4 = nullptr) {
  display.clear();
  display.setCol(0);
  display.set2X();
  display.println(title);
  display.set1X();
  display.println(line1);
  display.println(line2);
  display.println(line3);
  if (line4) display.println(line4);
}

bool getSnapshot(usb_hid_learning_snapshot_t& snapshot) {
  return inputusb_generic_learning_snapshot(wizardDevice, &snapshot);
}

// The shared inverted selection bar (owner, 2026-11-26).
void printChoiceRow(uint8_t row, const char* label, bool selected) {
  display.setCursor(0, row);
  display.setInvertMode(selected);
  display.print(' ');
  display.print(label);
  while (display.col() < 128) display.ssd1306WriteRamBuf(0);
  display.setInvertMode(false);
}

void drawChoiceHeader() {
  display.setFont(System5x7);
  display.setCursor(0, 0);
  display.print("L:NEXT  R:SELECT");
}

uint8_t buttonDestinationForStep(uint8_t step);
void drawWizardPad(uint8_t highlightedPrompt, int8_t highlightedAxis,
                   bool fillTarget);
void loadFullBaseMapping(const usb_hid_learning_snapshot_t& snapshot);
void initializeVisiblePad(const usb_hid_learning_snapshot_t& snapshot);
void beginManualDirectionSteps(const usb_hid_learning_snapshot_t& snapshot);


void drawDatabaseQuickCheckPad(
    const usb_hid_learning_snapshot_t& snapshot) {
  quickCheckDpad = snapshot.mapped_dpad_mask;
  quickCheckFace = snapshot.mapped_face_buttons;

  const PadButton* layout = menu_pad_layouts_internal::padLayoutUsbLuna;
  const uint8_t layoutCount =
      menu_pad_layouts_internal::PAD_LAYOUT_USB_LUNA_COUNT;

  const uint32_t state = static_cast<uint32_t>(quickCheckDpad) |
                         (static_cast<uint32_t>(quickCheckFace) << 4);
  constexpr uint8_t kQuickCheckRow = 2;
  menu_main_display_internal::drawPadLayoutPreview(
      layout, layoutCount, state, kPadLeft, kQuickCheckRow);
  display.setFont(System5x7);
}
void renderDatabaseQuickCheck(
    const usb_hid_learning_snapshot_t& snapshot) {
  loadFullBaseMapping(snapshot);
  renderLines("TEST", "TRY INPUTS", "L=FIX", "R=OK");
  drawDatabaseQuickCheckPad(snapshot);
}
void renderLayoutChoice(const usb_hid_learning_snapshot_t& snapshot) {
  uint8_t first = 0;
  if (styleChoiceIndex >= kStyleRows) {
    first = styleChoiceIndex - kStyleRows + 1;
  }
  if (first + kStyleRows > kStyleChoiceCount) {
    first = kStyleChoiceCount - kStyleRows;
  }

  display.clear();
  drawChoiceHeader();
  display.setCursor(0, 1);
  display.print("CONTROLLER STYLE");
  display.setCursor(0, 2);
  if (kRequireManualDirections) {
    // The arcade session teaches one movement control and has no stick output.
    char descriptorInfo[22];
    snprintf(descriptorInfo, sizeof(descriptorInfo), "%u HID buttons",
             snapshot.descriptor_button_count);
    display.print(descriptorInfo);
  } else {
    display.print("Sticks are set later");
  }
  for (uint8_t row = 0; row < kStyleRows; ++row) {
    const uint8_t choice = first + row;
    printChoiceRow(3 + row, kStyleChoices[choice].label, choice == styleChoiceIndex);
  }
}

void applyControlsChoice() {
  hasShoulders = controlsChoiceIndex != 0;
  triggerType = (controlsChoiceIndex == 2 || controlsChoiceIndex == 5)
      ? HID_MAPPING_LAYOUT_TRIGGER_DIGITAL
      : controlsChoiceIndex >= 3
      ? HID_MAPPING_LAYOUT_TRIGGER_ANALOG
      : 0;
  hasGrips = controlsChoiceIndex >= 4;

}

void selectControlsFromLayout(uint8_t layout) {
  const uint8_t knownTriggerType = hidMappingLayoutTriggerType(layout);
  controlsChoiceIndex =
      knownTriggerType == HID_MAPPING_LAYOUT_TRIGGER_ANALOG
      ? (hidMappingLayoutHasGrips(layout) ? 4 : 3)
      : knownTriggerType == HID_MAPPING_LAYOUT_TRIGGER_DIGITAL
      ? (hidMappingLayoutHasGrips(layout) ? 5 : 2)
      : hidMappingLayoutHasShoulders(layout)
      ? 1
      : 0;
  applyControlsChoice();
}

bool profileHasAnalogTriggerPair(const HidMappingProfile& profile) {
  return profile.axis_source[4] != HID_MAPPING_SOURCE_NONE &&
         profile.axis_source[5] != HID_MAPPING_SOURCE_NONE;
}

void renderControlsChoice() {
  static const char* const labels[] = {
      "None",
      "L+R",
      "L1+L2+R1+R2",
      "LB+LT+RB+RT",
      "LB+LT+RB+RT+GL+GR",
      "L1-3+R1-3+GL+GR",
  };
  display.clear();
  drawChoiceHeader();
  for (uint8_t index = 0; index < 6; ++index) {
    printChoiceRow(2 + index, labels[index], index == controlsChoiceIndex);
  }
}
void drawMappingHeader() {
  display.setFont(System5x7);
  display.setCursor(0, 0);
  display.print(wizardState == WizardState::Directions && wizardStep > 0
                    ? "LEFT:RESTART" : "LEFT:PREV");
  display.setCursor(0, 1);
  display.print(wizardState == WizardState::Directions ? "RELEASE"
                                                     : "RIGHT:SKIP");
}

void drawWizardGlyph(uint8_t prompt, uint8_t col, uint8_t row,
                     char on, char off, uint8_t highlightedPrompt) {
  if (!(visibleButtonPrompts & promptBit(prompt)) &&
      prompt != highlightedPrompt) {
    return;
  }
  display.setCursor(col, row);
  const bool active = prompt == highlightedPrompt && padTargetFillOn;
  display.print(active ? on : off);
}

void drawWizardPad(uint8_t highlightedPrompt, int8_t highlightedAxis,
                   bool fillTarget = true) {
  padTargetFillOn = fillTarget;
  display.setFont(ReflexPad5x7);

  drawWizardGlyph(BUTTON_PROMPT_LEFT_TRIGGER, kPadLeft + 1, 1,
                  PAD_SHOULDER_ON, PAD_SHOULDER_OFF,
                  highlightedAxis == 4 ? BUTTON_PROMPT_LEFT_TRIGGER
                                       : highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_LEFT_SHOULDER, kPadLeft + 13, 1,
                  PAD_SHOULDER_ON, PAD_SHOULDER_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_RIGHT_SHOULDER, kPadLeft + 43, 1,
                  PAD_SHOULDER_ON, PAD_SHOULDER_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_RIGHT_TRIGGER, kPadLeft + 55, 1,
                  PAD_SHOULDER_ON, PAD_SHOULDER_OFF,
                  highlightedAxis == 5 ? BUTTON_PROMPT_RIGHT_TRIGGER
                                       : highlightedPrompt);

  drawWizardGlyph(BUTTON_PROMPT_SELECT, kPadLeft + 18, 2,
                  PAD_VERTICAL_RECT_ON, PAD_VERTICAL_RECT_OFF,
                  highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_HOME, kPadLeft + 30, 2,
                  PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_SHARE, kPadLeft + 36, 2,
                  PAD_VERTICAL_RECT_ON, PAD_VERTICAL_RECT_OFF,
                  highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_START, kPadLeft + 48, 2,
                  PAD_VERTICAL_RECT_ON, PAD_VERTICAL_RECT_OFF,
                  highlightedPrompt);

  drawWizardGlyph(BUTTON_PROMPT_UP, kPadLeft + 6, 3,
                  PAD_UP_ON, PAD_UP_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_LEFT, kPadLeft, 4,
                  PAD_LEFT_ON, PAD_LEFT_OFF, highlightedPrompt);
  display.setCursor(kPadLeft + 6, 4);
  display.print((char)PAD_DPAD_CENTER);
  drawWizardGlyph(BUTTON_PROMPT_RIGHT, kPadLeft + 12, 4,
                  PAD_RIGHT_ON, PAD_RIGHT_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_DOWN, kPadLeft + 6, 5,
                  PAD_DOWN_ON, PAD_DOWN_OFF, highlightedPrompt);

  if (selectedStyleUsesSixControls()) {
    drawWizardGlyph(BUTTON_PROMPT_WEST, kPadLeft + 39, 3,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_NORTH, kPadLeft + 45, 3,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_Z, kPadLeft + 51, 3,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_SOUTH, kPadLeft + 39, 5,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_EAST, kPadLeft + 45, 5,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_C, kPadLeft + 51, 5,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
  } else {
    drawWizardGlyph(BUTTON_PROMPT_NORTH, kPadLeft + 45, 3,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_WEST, kPadLeft + 39, 4,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_EAST, kPadLeft + 51, 4,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
    drawWizardGlyph(BUTTON_PROMPT_SOUTH, kPadLeft + 45, 5,
                    PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
  }

  const bool showLeftStick = axisSources[0] != HID_MAPPING_SOURCE_NONE ||
                             axisSources[1] != HID_MAPPING_SOURCE_NONE ||
                             highlightedAxis == 0 || highlightedAxis == 1;
  const bool showRightStick = axisSources[2] != HID_MAPPING_SOURCE_NONE ||
                              axisSources[3] != HID_MAPPING_SOURCE_NONE ||
                              highlightedAxis == 2 || highlightedAxis == 3;
  if (showLeftStick) {
    display.setCursor(kPadLeft + 18, 6);
    display.print((highlightedAxis == 0 || highlightedAxis == 1) &&
                          padTargetFillOn
                      ? (char)PAD_FACE_ON : (char)PAD_FACE_OFF);
  }
  if (showRightStick) {
    display.setCursor(kPadLeft + 42, 6);
    display.print((highlightedAxis == 2 || highlightedAxis == 3) &&
                          padTargetFillOn
                      ? (char)PAD_FACE_ON : (char)PAD_FACE_OFF);
  }
  drawWizardGlyph(BUTTON_PROMPT_LEFT_STICK, kPadLeft + 24, 6,
                  PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_RIGHT_STICK, kPadLeft + 48, 6,
                  PAD_FACE_ON, PAD_FACE_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_GL, kPadLeft + 24, 7,
                  PAD_RECT_ON, PAD_RECT_OFF, highlightedPrompt);
  drawWizardGlyph(BUTTON_PROMPT_GR, kPadLeft + 48, 7,
                  PAD_RECT_ON, PAD_RECT_OFF, highlightedPrompt);
  display.setFont(System5x7);
}

void startTargetFillBlink() {
  targetFillOn = true;
  targetBlinkChangedAtMs = millis();
}

#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
uint8_t promptCount(uint32_t prompts) {
  uint8_t count = 0;
  for (; prompts; prompts &= prompts - 1u) ++count;
  return count;
}
// Button progress counts the prompts this teach asks; directions have their
// own four. A prompt skipped with Mode still counts: it was asked.
uint8_t buttonPromptPosition(uint8_t step, uint8_t* total) {
  if (total) *total = promptCount(askedButtonPrompts);
  return promptCount(askedButtonPrompts & ((promptBit(step) << 1) - 1u));
}
bool axisDestinationSupported(uint8_t destination);
// Axis progress counts the destinations this teach can ask: only the analog
// triggers, because movement is taught as directions first.
uint8_t axisPromptPosition(uint8_t step, uint8_t* total) {
  uint8_t position = 0, count = 0;
  for (uint8_t destination = 0; destination < HID_MAPPING_AXIS_COUNT;
       ++destination) {
    if (!axisDestinationSupported(destination)) continue;
    ++count;
    if (destination <= step) position = count;
  }
  if (total) *total = count;
  return position;
}
#endif

void renderButtonStep(bool captured = false) {
  if (!captured) startTargetFillBlink();
  char progress[11];
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
  uint8_t total = 4;
  const unsigned shown = wizardState == WizardState::Directions
      ? wizardStep + 1u : buttonPromptPosition(wizardStep, &total);
  snprintf(progress, sizeof(progress), "%u / %u", shown, unsigned(total));
#else
  snprintf(progress, sizeof(progress), "%u / %u",
           wizardStep + 1, wizardState == WizardState::Directions ? 4u
               : static_cast<unsigned>(BUTTON_PROMPT_COUNT));
#endif
  display.clear();
  drawMappingHeader();
  display.setCursor(0, 2);
  display.print(wizardState == WizardState::Directions ? "MAP MOVE" : "MAP BUTTON");
  display.setCursor(0, 3);
  display.print(progress);
  const PromptText* prompt = &kButtonPrompt[wizardStep];
  PromptText namedShoulder{};
  if (wizardState == WizardState::Directions) {
    namedShoulder = {"MOVEMENT", kButtonPrompt[wizardStep].line2};
    prompt = &namedShoulder;
  } else if (wizardStep == BUTTON_PROMPT_LEFT_SHOULDER) {
    if (selectedStyle() == HID_MAPPING_LAYOUT_RACING_WHEEL) {
      namedShoulder = {"PADDLE L", "SHIFT DN"};
    } else {
      namedShoulder = {"LEFT", triggerType == HID_MAPPING_LAYOUT_TRIGGER_ANALOG
                                   ? "LB" : triggerType ==
                                       HID_MAPPING_LAYOUT_TRIGGER_DIGITAL
                                   ? "L1" : "L"};
    }
    prompt = &namedShoulder;
  } else if (wizardStep == BUTTON_PROMPT_RIGHT_SHOULDER) {
    if (selectedStyle() == HID_MAPPING_LAYOUT_RACING_WHEEL) {
      namedShoulder = {"PADDLE R", "SHIFT UP"};
    } else {
      namedShoulder = {"RIGHT", triggerType == HID_MAPPING_LAYOUT_TRIGGER_ANALOG
                                    ? "RB" : triggerType ==
                                        HID_MAPPING_LAYOUT_TRIGGER_DIGITAL
                                    ? "R1" : "R"};
    }
    prompt = &namedShoulder;
  } else if (wizardStep == BUTTON_PROMPT_LEFT_TRIGGER) {
    namedShoulder = {"LEFT", "L2"};
    prompt = &namedShoulder;
  } else if (wizardStep == BUTTON_PROMPT_RIGHT_TRIGGER) {
    namedShoulder = {"RIGHT", "R2"};
    prompt = &namedShoulder;
  }
  display.setCursor(0, 4);
  display.print(prompt->line1);
  display.setCursor(0, 5);
  display.print(prompt->line2);
  display.setCursor(0, 7);
  display.print(captured ? "CAPTURED" : "PRESS IT");
  drawWizardPad(wizardStep, -1, captured || targetFillOn);
}

void renderAxisStep(bool captured = false) {
  if (!captured) startTargetFillBlink();
  char progress[11];
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
  uint8_t total = 0;
  const unsigned shown = axisPromptPosition(wizardStep, &total);
  snprintf(progress, sizeof(progress), "%u / %u", shown, unsigned(total));
#else
  snprintf(progress, sizeof(progress), "%u / %u",
           wizardStep + 1, HID_MAPPING_AXIS_COUNT);
#endif
  display.clear();
  drawMappingHeader();
  display.setCursor(0, 2);
  display.print("MAP ANALOG");
  display.setCursor(0, 3);
  display.print(progress);
  const PromptText* axisPrompt = &kAxisPrompt[wizardStep];
  PromptText wheelAxis{};
  if (selectedStyle() == HID_MAPPING_LAYOUT_RACING_WHEEL) {
    if (wizardStep == 0) {
      wheelAxis = {"WHEEL", "TURN RIGHT"};
      axisPrompt = &wheelAxis;
    } else if (wizardStep == 4) {
      wheelAxis = {"BRAKE", "PRESS"};
      axisPrompt = &wheelAxis;
    } else if (wizardStep == 5) {
      wheelAxis = {"GAS PEDAL", "PRESS"};
      axisPrompt = &wheelAxis;
    }
  }
  display.setCursor(0, 4);
  display.print(axisPrompt->line1);
  display.setCursor(0, 5);
  display.print(axisPrompt->line2);
  display.setCursor(0, 7);
  display.print(captured ? "CAPTURED" : "MOVE/HOLD");
  drawWizardPad(HID_MAPPING_SOURCE_NONE, wizardStep,
                captured || targetFillOn);
}

bool sourceAlreadyUsed(const uint8_t* sources, uint8_t count, uint8_t source) {
  for (uint8_t i = 0; i < count; ++i) {
    if (sources[i] == source) return true;
  }
  return false;
}

bool buttonSourceAlreadyUsed(uint8_t source) {
  return sourceAlreadyUsed(buttonSources, HID_MAPPING_BUTTON_COUNT, source) ||
         sourceAlreadyUsed(dpadButtonSources, 4, source);
}

uint8_t buttonDestinationForStep(uint8_t step) {
  switch (step) {
    case BUTTON_PROMPT_SOUTH: return 0;
    case BUTTON_PROMPT_EAST: return 1;
    case BUTTON_PROMPT_WEST: return 2;
    case BUTTON_PROMPT_NORTH: return 3;
    case BUTTON_PROMPT_LEFT_SHOULDER: return 4;
    case BUTTON_PROMPT_RIGHT_SHOULDER: return 5;
    case BUTTON_PROMPT_LEFT_TRIGGER: return 6;
    case BUTTON_PROMPT_RIGHT_TRIGGER: return 7;
    case BUTTON_PROMPT_LEFT_STICK: return 8;
    case BUTTON_PROMPT_RIGHT_STICK: return 9;
    case BUTTON_PROMPT_START: return 10;
    case BUTTON_PROMPT_SELECT: return 11;
    case BUTTON_PROMPT_HOME: return 12;
    case BUTTON_PROMPT_SHARE: return 13;
    case BUTTON_PROMPT_C: return 14;
    case BUTTON_PROMPT_Z: return 15;
    case BUTTON_PROMPT_GL: return 17;
    case BUTTON_PROMPT_GR: return 18;
    default: return HID_MAPPING_SOURCE_NONE;
  }
}

void initializeBaseProfile(
    const usb_hid_learning_snapshot_t& snapshot) {
  databaseCandidate = snapshot.database_mapping_candidate;
  baseProfileAvailable =
      inputusb_generic_copy_active_mapping(wizardDevice, &baseProfile);
  useAutomaticBase = baseProfileAvailable;
  if (!baseProfileAvailable) return;

  // SDL cannot prove a physical controller shape, but its candidate still
  // carries the best inferred four-face/capability layout. Use that for the
  // initial live preview; choosing Left returns to the complete style wizard.
  const uint8_t style = hidMappingControllerStyle(baseProfile.layout);
  if (kBaseProfileSetsLayoutChoices && style != HID_MAPPING_LAYOUT_UNSPECIFIED &&
      hidMappingControllerStyleValid(style)) {
    for (uint8_t index = 0; index < kStyleChoiceCount; ++index) {
      if (kStyleChoices[index].style == style) {
        styleChoiceIndex = index;
        break;
      }
    }
  }
  if (kBaseProfileSetsLayoutChoices) selectControlsFromLayout(baseProfile.layout);
  if (profileHasAnalogTriggerPair(baseProfile)) {
    controlsChoiceIndex = hidMappingLayoutHasGrips(baseProfile.layout) ? 4 : 3;
    applyControlsChoice();
  }
}
bool buttonPromptSupported(
    uint8_t step, const usb_hid_learning_snapshot_t& snapshot) {
  if (!faceButtonPromptSupported(step)) {
    return false;
  }
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
  if (step == BUTTON_PROMPT_HOME || step == BUTTON_PROMPT_SHARE) return false;
  if ((step == BUTTON_PROMPT_C || step == BUTTON_PROMPT_Z) &&
      snapshot.descriptor_button_count < kMinimumButtonsForFaceCZ) {
    return false;
  }
#endif
  if (!hasShoulders &&
      (step == BUTTON_PROMPT_LEFT_SHOULDER ||
       step == BUTTON_PROMPT_RIGHT_SHOULDER)) {
    return false;
  }
  if (triggerType != HID_MAPPING_LAYOUT_TRIGGER_DIGITAL &&
      (step == BUTTON_PROMPT_LEFT_TRIGGER ||
       step == BUTTON_PROMPT_RIGHT_TRIGGER)) {
    return false;
  }
  if (!hasGrips &&
      (step == BUTTON_PROMPT_GL || step == BUTTON_PROMPT_GR)) {
    return false;
  }
  if (step == BUTTON_PROMPT_LEFT_STICK ||
      step == BUTTON_PROMPT_RIGHT_STICK) {
    const uint8_t axis =
        step == BUTTON_PROMPT_LEFT_STICK ? 0 : 2;
    return controlsChoiceIndex == 5 ||
           (axisSources[axis] != HID_MAPPING_SOURCE_NONE &&
            axisSources[axis + 1] != HID_MAPPING_SOURCE_NONE);
  }
  (void)snapshot;
  return true;
}

bool buttonStepShouldSkip(uint8_t step,
                          const usb_hid_learning_snapshot_t& snapshot) {
  if (!buttonPromptSupported(step, snapshot)) {
    return true;
  }
  if (isDpadPrompt(step) && (semanticDpadProven || mappingHasBaseDpad)) {
    return true;
  }
  if (kRequireManualDirections && isDpadPrompt(step)) return true;
  if (!isDpadPrompt(step)) {
    const uint8_t destination = buttonDestinationForStep(step);
    if (destination != HID_MAPPING_SOURCE_NONE &&
        buttonSources[destination] != HID_MAPPING_SOURCE_NONE) {
      return true;
    }
  }
  return false;
}

bool hasUnusedAxis(const usb_hid_learning_snapshot_t& snapshot) {
  for (uint8_t source = 0; source < USB_HID_LEARNING_AXIS_COUNT; ++source) {
    if ((snapshot.axis_valid_mask & (1u << source)) &&
        !(kRequireManualDirections && directionCapture.usesAxis(source)) &&
        !sourceAlreadyUsed(axisSources, HID_MAPPING_AXIS_COUNT, source)) {
      return true;
    }
  }
  return false;
}

bool axisDestinationSupported(uint8_t destination) {
  if (destination >= 4) {
    return triggerType == HID_MAPPING_LAYOUT_TRIGGER_ANALOG;
  }
  // The chosen movement control was already taught into the digital frame.
  if (kRequireManualDirections) return false;
  switch (selectedStyle()) {
    case HID_MAPPING_LAYOUT_N64:
      return destination < 2;
    case HID_MAPPING_LAYOUT_VIRTUAL_BOY:
      return false;
    case HID_MAPPING_LAYOUT_RACING_WHEEL:
      return destination == 0;
    default:
      return true;
  }
}

bool axisStepShouldSkip(
    uint8_t destination, const usb_hid_learning_snapshot_t& snapshot) {
  return !axisDestinationSupported(destination) ||
         axisSources[destination] != HID_MAPPING_SOURCE_NONE ||
         !hasUnusedAxis(snapshot);
}

void captureAxisBaseline(const usb_hid_learning_snapshot_t& snapshot) {
  memcpy(axisBaseline, snapshot.axes, sizeof(axisBaseline));
  stateStartedMs = millis();
}

void captureAxisRest(const usb_hid_learning_snapshot_t& snapshot) {
  memcpy(axisRest, snapshot.axes, sizeof(axisRest));
  axisRestKnown = snapshot.axis_valid_mask;
}

// Returns the free axis pushed furthest from rest, or HID_MAPPING_SOURCE_NONE.
// An axis counts once it has moved an eighth of its declared range since this
// prompt opened. A fixed count let the idle wobble of a 16-bit stick answer
// the prompt. Movement back toward rest is a stick being let go after the last
// prompt, so it does not count.
uint8_t findPushedAxis(const usb_hid_learning_snapshot_t& snapshot) {
  uint8_t pushedSource = HID_MAPPING_SOURCE_NONE;
  int64_t pushedShare = 0;
  for (uint8_t source = 0; source < USB_HID_LEARNING_AXIS_COUNT; ++source) {
    const uint16_t bit = static_cast<uint16_t>(1u << source);
    if (!(snapshot.axis_valid_mask & bit) ||
        (kRequireManualDirections && directionCapture.usesAxis(source)) ||
        sourceAlreadyUsed(axisSources, HID_MAPPING_AXIS_COUNT, source)) {
      continue;
    }
    const int64_t value = snapshot.axes[source];
    if (!(axisRestKnown & bit)) {
      // This axis had not reported yet when the prompts began.
      axisRest[source] = axisBaseline[source] = snapshot.axes[source];
      axisRestKnown |= bit;
      continue;
    }
    int64_t range = static_cast<int64_t>(snapshot.axis_max[source]) -
                    snapshot.axis_min[source];
    if (range <= 0) range = 64;
    const int64_t threshold = (range + 7) / 8;
    const int64_t fromRest = value - axisRest[source];
    const int64_t distance = fromRest < 0 ? -fromRest : fromRest;
    if (distance * 2 < threshold) axisBaseline[source] = axisRest[source];
    const int64_t moved = value - axisBaseline[source];
    if (distance < threshold || (moved < 0 ? -moved : moved) < threshold ||
        (moved < 0) != (fromRest < 0)) {
      continue;
    }
    const int64_t share = distance * 1024 / range;
    if (share > pushedShare) {
      pushedShare = share;
      pushedSource = source;
    }
  }
  return pushedSource;
}

void loadFullBaseMapping(
    const usb_hid_learning_snapshot_t& snapshot) {
  clearMappingAssignments();
  if (!baseProfileAvailable) return;

  memcpy(buttonSources, baseProfile.button_source, sizeof(buttonSources));
  memcpy(axisSources, baseProfile.axis_source, sizeof(axisSources));
  memcpy(axisFlags, baseProfile.axis_flags, sizeof(axisFlags));
  memcpy(axisCenters, baseProfile.axis_center, sizeof(axisCenters));
  if (baseProfile.flags & HID_MAPPING_PROFILE_BUTTON_DPAD) {
    for (uint8_t direction = 0; direction < 4; ++direction) {
      dpadButtonSources[direction] =
          hidMappingProfileButtonDpadSource(baseProfile, direction);
    }
  }
  // Only a profile that somebody stood behind counts as already having
  // directions. The automatic default enables the hat purely because the
  // descriptor declares one, which is the assumption that hid this bug.
  const bool baseIsAuthoritative =
      (baseProfile.flags & (HID_MAPPING_PROFILE_LEARNED |
                            HID_MAPPING_PROFILE_DATABASE_CONFIRMED)) != 0;
  mappingHasBaseDpad =
      (baseProfile.flags & (HID_MAPPING_PROFILE_BUTTON_DPAD |
                            HID_MAPPING_PROFILE_AXIS_DPAD)) != 0 ||
      (baseIsAuthoritative &&
       baseProfile.hat_source != HID_MAPPING_SOURCE_NONE);
  (void)snapshot;
}

void seedAutomaticMapping(
    const usb_hid_learning_snapshot_t& snapshot) {
  loadFullBaseMapping(snapshot);
  if (!baseProfileAvailable) return;

  // These physical capabilities are ambiguous in a generic SDL candidate.
  // Correction mode learns them explicitly; accepting the live preview keeps
  // the complete candidate through loadFullBaseMapping().
  const uint8_t ambiguousButtons[] = {4, 5, 6, 7, 14, 15, 17, 18};
  for (uint8_t destination : ambiguousButtons) {
    buttonSources[destination] = HID_MAPPING_SOURCE_NONE;
  }
  axisSources[4] = HID_MAPPING_SOURCE_NONE;
  axisSources[5] = HID_MAPPING_SOURCE_NONE;
  axisFlags[4] = 0;
  axisFlags[5] = 0;
  axisCenters[4] = 0;
  axisCenters[5] = 0;
}
void clearSeededFaceButtonAssignments() {
  buttonSources[0] = HID_MAPPING_SOURCE_NONE;
  buttonSources[1] = HID_MAPPING_SOURCE_NONE;
  buttonSources[2] = HID_MAPPING_SOURCE_NONE;
  buttonSources[3] = HID_MAPPING_SOURCE_NONE;
  buttonSources[14] = HID_MAPPING_SOURCE_NONE;
  buttonSources[15] = HID_MAPPING_SOURCE_NONE;
}

bool saveCurrentMapping(bool ignorePrompt) {
  saveMissedTriggerAxes = false;
  HidMappingProfile directions{};
  if (kRequireManualDirections && !directionCapture.apply(directions)) return false;
  return inputusb_generic_save_mapping(
      wizardDevice, buttonSources, dpadButtonSources, axisSources, axisFlags,
      axisCenters, classifiedLayout(), ignorePrompt,
      databaseCandidateAccepted,
      useAutomaticBase && baseProfileAvailable ? &baseProfile : nullptr,
      kRequireManualDirections ? &directions : nullptr, &saveMissedTriggerAxes);
}

void finishWizard(bool success) {
  wizardState = success ? WizardState::Saved : WizardState::Failed;
#if defined(ENABLE_USB2DB15_TEST_LOG)
  usb2db15TestLogWords(usb2db15_test_log::Wizard, uint32_t(wizardState), wizardStep);
#endif
  stateStartedMs = millis();
  captureFlashUntilMs = 0;
  if (success) {
    buzzer.playSave();
#if defined(ADAPT_CAP_MAPPING_EXPORT_STORE)
    const auto exportStatus = mappingExportLastStatus();
    // Modern2USB keeps its restart; the arcade session carries on with this
    // connection.
    const char* const footer =
        kRestartAfterSave ? "Restarting..." : "Continuing...";
    if (exportStatus == MappingExportStatus::Unavailable ||
        exportStatus == MappingExportStatus::WriteFailed) {
      renderLines("MAP SAVED", "SDL NOT CACHED", "PROFILE KEPT", footer);
    } else if (exportStatus == MappingExportStatus::SavedWithEviction) {
      renderLines("MAP SAVED", "EXPORT SAVED", "OLDER TEXT LOST", footer);
    } else
#endif
    renderLines("MAP SAVED", "APPLYING",
                kRestartAfterSave ? "RESTARTING" : "CONTINUING", "Please wait");
  } else if (saveMissedTriggerAxes) {
    // Nothing was written: the analog Controls choice had no LT/RT axis pair.
    renderLines("MAP FAILED", "NO LT/RT AXIS PAIR", "PICK DIGITAL L2/R2",
                "AUTO MAP KEPT", "R:CLOSE");
  } else {
    renderLines("MAP FAILED", "FLASH ERROR", "AUTO MAP KEPT",
                "R:CLOSE");
  }
  saveMissedTriggerAxes = false;
}

void initializeVisiblePad(
    const usb_hid_learning_snapshot_t& snapshot) {
  visibleButtonPrompts =
      BUTTON_PROMPT_COUNT == 32 ? 0xFFFFFFFFu
                                : ((1UL << BUTTON_PROMPT_COUNT) - 1u);
  for (uint8_t prompt = 0; prompt < BUTTON_PROMPT_COUNT; ++prompt) {
    if (!buttonPromptSupported(prompt, snapshot)) {
      visibleButtonPrompts &= ~promptBit(prompt);
    }
  }
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
  // Directions are taught first, in their own four prompts.
  askedButtonPrompts = visibleButtonPrompts &
      ~(promptBit(BUTTON_PROMPT_UP) | promptBit(BUTTON_PROMPT_DOWN) |
        promptBit(BUTTON_PROMPT_LEFT) | promptBit(BUTTON_PROMPT_RIGHT));
#endif
}

void skipUnavailableButtonSteps(
    const usb_hid_learning_snapshot_t& snapshot) {
  while (wizardStep < BUTTON_PROMPT_COUNT &&
         buttonStepShouldSkip(wizardStep, snapshot)) {
    if (!buttonPromptSupported(wizardStep, snapshot)) {
      visibleButtonPrompts &= ~promptBit(wizardStep);
    }
    wizardStep++;
  }
}

void beginButtonSteps(const usb_hid_learning_snapshot_t& snapshot) {
  wizardStep = 0;
  skipUnavailableButtonSteps(snapshot);
  wizardState = WizardState::Buttons;
  buttonCaptureArmed = snapshot.buttons == 0;
  previousButtons = snapshot.buttons;
  if (wizardStep >= BUTTON_PROMPT_COUNT) {
    finishWizard(saveCurrentMapping(false));
    return;
  }
  renderButtonStep();
}

void skipUnavailableAxisSteps(
    const usb_hid_learning_snapshot_t& snapshot) {
  while (wizardStep < HID_MAPPING_AXIS_COUNT &&
         axisStepShouldSkip(wizardStep, snapshot)) {
    wizardStep++;
  }
}

void beginAxisSteps(const usb_hid_learning_snapshot_t& snapshot) {
  initializeVisiblePad(snapshot);
  captureAxisRest(snapshot);
  wizardStep = 0;
  skipUnavailableAxisSteps(snapshot);
  if (wizardStep >= HID_MAPPING_AXIS_COUNT) {
    beginButtonSteps(snapshot);
    return;
  }
  wizardState = WizardState::Axes;
  captureAxisBaseline(snapshot);
  renderAxisStep();
}

void beginManualDirectionSteps(const usb_hid_learning_snapshot_t& snapshot) {
  clearMappingAssignments();
  useAutomaticBase = false;
  databaseCandidateAccepted = false;
  initializeVisiblePad(snapshot);
  wizardState = WizardState::Directions;
  wizardStep = 0;
  renderButtonStep();
}

void advanceDirectionStep(const usb_hid_learning_snapshot_t& snapshot) {
  if (++wizardStep == 4) beginAxisSteps(snapshot);
  else renderButtonStep();
}

void captureDirectionStep(const usb_hid_learning_snapshot_t& snapshot) {
  if (baseProfileAvailable && snapshot.report_id != baseProfile.key.report_id) return;
  HidDirectionSample sample;
  sample.buttons = snapshot.buttons & snapshot.button_valid_mask;
  sample.axis_negative = snapshot.axis_negative_mask;
  sample.axis_positive = snapshot.axis_positive_mask;
  sample.axis_valid = snapshot.axis_valid_mask;
  sample.dpad = snapshot.dpad_mask;
  sample.hat = snapshot.hat;
  sample.hat_present = snapshot.hat_present;
  if (!directionCapture.capture(wizardStep, sample, millis())) return;
  for (uint8_t d = 0; d < 4; ++d)
    dpadButtonSources[d] = directionCapture.buttonSource(d);
  renderButtonStep(true);
  captureFlashUntilMs = millis() + kCaptureFlashMs;
  buzzer.playMenuNav();
}

void advanceButtonStep(const usb_hid_learning_snapshot_t& snapshot) {
  wizardStep++;
  skipUnavailableButtonSteps(snapshot);
  buttonCaptureArmed = snapshot.buttons == 0;
  previousButtons = snapshot.buttons;
  if (wizardStep >= BUTTON_PROMPT_COUNT) {
    finishWizard(saveCurrentMapping(false));
    return;
  }
  renderButtonStep();
}

void advanceAxisStep(const usb_hid_learning_snapshot_t& snapshot) {
  wizardStep++;
  skipUnavailableAxisSteps(snapshot);
  if (wizardStep >= HID_MAPPING_AXIS_COUNT) {
    beginButtonSteps(snapshot);
    return;
  }
  captureAxisBaseline(snapshot);
  renderAxisStep();
}

void clearButtonStepMapping(uint8_t step) {
  if (isDpadPrompt(step)) {
    dpadButtonSources[dpadDirectionForPrompt(step)] = HID_MAPPING_SOURCE_NONE;
  } else {
    const uint8_t destination = buttonDestinationForStep(step);
    if (destination != HID_MAPPING_SOURCE_NONE) {
      buttonSources[destination] = HID_MAPPING_SOURCE_NONE;
    }
  }
  taughtButtonPrompts &= ~promptBit(step);
  visibleButtonPrompts |= promptBit(step);
}

// Steps back to the nearest axis prompt before `step` and clears only that
// one, whether it was answered or skipped with Mode. Before the first prompt
// this returns to the screen that led here.
void retreatToAxisBefore(uint8_t step,
                         const usb_hid_learning_snapshot_t& snapshot) {
  while (step > 0) {
    --step;
    if (!axisDestinationSupported(step) ||
        (axisSources[step] == HID_MAPPING_SOURCE_NONE &&
         !hasUnusedAxis(snapshot))) {
      continue;
    }
    wizardState = WizardState::Axes;
    wizardStep = step;
    axisSources[step] = HID_MAPPING_SOURCE_NONE;
    axisFlags[step] = 0;
    axisCenters[step] = 0;
    captureAxisBaseline(snapshot);
    renderAxisStep();
    return;
  }
  if (kRequireManualDirections) beginManualDirectionSteps(snapshot);
  else {
    wizardState = WizardState::Controls;
    renderControlsChoice();
  }
}

// Moving forward skips a prompt whose button is already known, which is how a
// seeded base profile avoids re-asking. Stepping back must still land on a
// prompt this teach captured, so that rule is waived for those prompts.
bool buttonStepRetreatSkips(uint8_t step,
                            const usb_hid_learning_snapshot_t& snapshot) {
  if (!isDpadPrompt(step) && (taughtButtonPrompts & promptBit(step))) {
    return !buttonPromptSupported(step, snapshot);
  }
  return buttonStepShouldSkip(step, snapshot);
}

void retreatButtonStep(const usb_hid_learning_snapshot_t& snapshot) {
  int16_t candidate = static_cast<int16_t>(wizardStep) - 1;
  while (candidate >= 0 &&
         buttonStepRetreatSkips(static_cast<uint8_t>(candidate), snapshot)) {
    candidate--;
  }
  if (candidate < 0) {
    retreatToAxisBefore(HID_MAPPING_AXIS_COUNT, snapshot);
    return;
  }
  wizardStep = static_cast<uint8_t>(candidate);
  clearButtonStepMapping(wizardStep);
  buttonCaptureArmed = snapshot.buttons == 0;
  previousButtons = snapshot.buttons;
  renderButtonStep();
}

void skipButtonStep(const usb_hid_learning_snapshot_t& snapshot) {
  clearButtonStepMapping(wizardStep);
  visibleButtonPrompts &= ~promptBit(wizardStep);
  advanceButtonStep(snapshot);
}

// The first pad that waits for its setup and was not cancelled. One cancelled
// pad must not hide the next.
uint8_t nextPendingDevice() {
  uint8_t next = 0xFF;
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    const uint32_t connection = inputusb_generic_mapping_pending(slot);
    if (connection == 0) {
      dismissedConnections[slot] = 0;
    } else if (next == 0xFF && connection != dismissedConnections[slot]) {
      next = slot;
    }
  }
  return next;
}

}  // namespace

bool hidMappingWizardActive = false;

bool hidMappingWizardPending() {
  if (hidMappingWizardActive) return true;
  const uint8_t pendingDevice = nextPendingDevice();
  if (pendingDevice == 0xFF) return false;
  if (!displayRuntimeAvailable()) {
    (void)inputusb_generic_accept_current_mapping(pendingDevice);
    return false;
  }
  return true;
}

#if ADAPT_ARCADE_PLAYER_COUNT > 1
uint8_t hidMappingWizardPlayer() {
  return hidMappingWizardActive ? wizardDevice : nextPendingDevice();
}
#endif

bool restartHidMappingWizard(uint8_t deviceIndex) {
  if (!displayRuntimeAvailable()) {
    return inputusb_generic_accept_current_mapping(deviceIndex);
  }
  usb_hid_learning_snapshot_t snapshot{};
  if (!inputusb_generic_learning_snapshot(deviceIndex, &snapshot) ||
      !snapshot.needs_mapping) {
    return false;
  }

  wizardDevice = deviceIndex;
  dismissedConnections[deviceIndex] = 0;
  resetLearnedMapping();
  initializeBaseProfile(snapshot);
  hidMappingWizardActive = true;
  resetIdleTimer();
  stateStartedMs = millis();
  if (!kRequireManualDirections && databaseCandidate && baseProfileAvailable) {
    wizardState = WizardState::DatabaseQuickCheck;
    renderDatabaseQuickCheck(snapshot);
  } else {
    wizardState = WizardState::Layout;
    renderLayoutChoice(snapshot);
  }
  return true;
}

void cancelHidMappingWizard() {
  if (hidMappingWizardActive && wizardState != WizardState::Saved) {
    // Dismiss only for this attachment.
    dismissedConnections[wizardDevice] = inputusb_generic_mapping_pending(wizardDevice);
  }
  hidMappingWizardActive = false;
  wizardState = WizardState::Idle;
  resetIdleTimer();
  forceMainDisplayRefresh();
}

bool handleHidMappingWizard(ButtonEvent modeEvent, ButtonEvent resetEvent) {
  if (!hidMappingWizardActive) {
    const uint8_t pendingDevice = nextPendingDevice();
    if (pendingDevice == 0xFF || !restartHidMappingWizard(pendingDevice)) return false;
  }

  usb_hid_learning_snapshot_t snapshot{};
  if (!getSnapshot(snapshot)) {
    cancelHidMappingWizard();
    return true;
  }

#if defined(ENABLE_USB2DB15_TEST_LOG)
  usb2db15TestLogWords(usb2db15_test_log::Wizard, uint32_t(wizardState), wizardStep,
      snapshot.buttons, snapshot.button_valid_mask, snapshot.dpad_mask | (uint32_t(snapshot.hat) << 8),
      snapshot.axis_negative_mask | (uint32_t(snapshot.axis_positive_mask) << 16));
#endif

  if (modeEvent == BTN_EVENT_LONG || resetEvent == BTN_EVENT_LONG) {
    cancelHidMappingWizard();
    return true;
  }

  if (captureFlashUntilMs != 0) {
    if (static_cast<int32_t>(millis() - captureFlashUntilMs) < 0) {
      return true;
    }
    captureFlashUntilMs = 0;
    if (wizardState == WizardState::Directions) {
      advanceDirectionStep(snapshot);
    } else if (wizardState == WizardState::Buttons) {
      advanceButtonStep(snapshot);
    } else if (wizardState == WizardState::Axes) {
      advanceAxisStep(snapshot);
    }
    return true;
  }

  if ((wizardState == WizardState::Directions ||
       wizardState == WizardState::Buttons ||
       wizardState == WizardState::Axes) &&
      millis() - targetBlinkChangedAtMs >= kTargetBlinkMs) {
    // Redraw only the pad glyphs. The controller outline and left-side text
    // stay steady while the requested control alternates filled/unfilled.
    targetFillOn = !targetFillOn;
    targetBlinkChangedAtMs = millis();
    if (wizardState == WizardState::Directions || wizardState == WizardState::Buttons) {
      drawWizardPad(wizardStep, -1, targetFillOn);
    } else {
      drawWizardPad(HID_MAPPING_SOURCE_NONE, wizardStep, targetFillOn);
    }
  }

  switch (wizardState) {
    case WizardState::Layout:
      if (resetEvent == BTN_EVENT_SINGLE) {
        styleChoiceIndex =
            static_cast<uint8_t>((styleChoiceIndex + 1) % kStyleChoiceCount);
        renderLayoutChoice(snapshot);
        buzzer.playMenuNav();
      } else if (modeEvent == BTN_EVENT_SINGLE) {
        if (selectedStyle() == HID_MAPPING_LAYOUT_RACING_WHEEL &&
            controlsChoiceIndex == 0) {
          controlsChoiceIndex = snapshot.descriptor_axis_count >= 3 ? 3 : 2;
          applyControlsChoice();
        }
        wizardState = WizardState::Controls;
        renderControlsChoice();
        buzzer.playMenuNav();
      }
      break;

    case WizardState::Controls:
      if (resetEvent == BTN_EVENT_SINGLE) {
        controlsChoiceIndex = static_cast<uint8_t>(
            (controlsChoiceIndex + 1) % 6);
        applyControlsChoice();
        renderControlsChoice();
        buzzer.playMenuNav();
      } else if (modeEvent == BTN_EVENT_SINGLE) {
        if (kRequireManualDirections) {
          beginManualDirectionSteps(snapshot);
        } else if (selectedFaceButtonCount() < 4) {
          databaseCandidateAccepted = false;
          seedAutomaticMapping(snapshot);
          clearSeededFaceButtonAssignments();
          beginAxisSteps(snapshot);
        } else if (useAutomaticBase && baseProfileAvailable) {
          wizardState = WizardState::DatabaseQuickCheck;
          renderDatabaseQuickCheck(snapshot);
        } else {
          databaseCandidateAccepted = false;
          if (useAutomaticBase) {
            seedAutomaticMapping(snapshot);
          } else {
            clearMappingAssignments();
          }
          beginAxisSteps(snapshot);
        }
        buzzer.playMenuNav();
      }
      break;
    case WizardState::DatabaseQuickCheck:
      if (snapshot.mapped_dpad_mask != quickCheckDpad ||
          snapshot.mapped_face_buttons != quickCheckFace) {
        drawDatabaseQuickCheckPad(snapshot);
      }
      if (resetEvent == BTN_EVENT_SINGLE) {
        useAutomaticBase = false;
        databaseCandidateAccepted = false;
        clearMappingAssignments();
        wizardState = WizardState::Layout;
        renderLayoutChoice(snapshot);
        buzzer.playMenuNav();
      } else if (modeEvent == BTN_EVENT_SINGLE) {
        // Only an SDL candidate can be confirmed as it stands. A default or
        // earlier map is saved as previewed, with the style and controls that
        // were just picked; confirming it always failed as a "FLASH ERROR".
        finishWizard(databaseCandidate
                         ? inputusb_generic_confirm_database_mapping(wizardDevice)
                         : saveCurrentMapping(false));
      }
      break;

    case WizardState::Directions:
      if (resetEvent == BTN_EVENT_SINGLE) {
        if (wizardStep == 0) {
          wizardState = WizardState::Controls;
          renderControlsChoice();
        } else beginManualDirectionSteps(snapshot);
        buzzer.playMenuNav();
      } else {
        // No skip: all four directions must be taught before action buttons.
        captureDirectionStep(snapshot);
      }
      break;

    case WizardState::Buttons: {
      if (resetEvent == BTN_EVENT_SINGLE) {
        retreatButtonStep(snapshot);
        buzzer.playMenuNav();
        break;
      }
      if (modeEvent == BTN_EVENT_SINGLE) {
        skipButtonStep(snapshot);
        buzzer.playMenuNav();
        break;
      }
      if (isDpadPrompt(wizardStep) && !mappingHasBaseDpad &&
          ((snapshot.hat_present && snapshot.hat <= 7) ||
           snapshot.dpad_mask != 0)) {
        // The pad moved its own d-pad, so the remaining directions follow it
        // and nothing needs teaching.
        semanticDpadProven = true;
        for (uint8_t direction = 0; direction < 4; ++direction) {
          dpadButtonSources[direction] = HID_MAPPING_SOURCE_NONE;
        }
        skipButtonStep(snapshot);
        buzzer.playMenuNav();
        break;
      }
      if (snapshot.buttons == 0) buttonCaptureArmed = true;
      const uint32_t newlyPressed = snapshot.buttons & ~previousButtons;
      previousButtons = snapshot.buttons;
      // A chord consumes the press until every button is released. Testing
      // the full held state also rejects a new button added to a held one.
      if (snapshot.buttons & (snapshot.buttons - 1u)) {
        buttonCaptureArmed = false;
        break;
      }
      if (!buttonCaptureArmed || newlyPressed == 0) break;
      for (uint8_t source = 0; source < 32; ++source) {
        if (!(newlyPressed & (1u << source)) ||
            buttonSourceAlreadyUsed(source)) {
          continue;
        }
        if (isDpadPrompt(wizardStep)) {
          dpadButtonSources[dpadDirectionForPrompt(wizardStep)] = source;
        } else {
          const uint8_t destination = buttonDestinationForStep(wizardStep);
          if (destination == HID_MAPPING_SOURCE_NONE) break;
          buttonSources[destination] = source;
          taughtButtonPrompts |= promptBit(wizardStep);
        }
        visibleButtonPrompts |= promptBit(wizardStep);
        buttonCaptureArmed = false;
        renderButtonStep(true);
        captureFlashUntilMs = millis() + kCaptureFlashMs;
        buzzer.playMenuNav();
        break;
      }
      break;
    }

    case WizardState::Axes: {
      if (resetEvent == BTN_EVENT_SINGLE) {
        retreatToAxisBefore(wizardStep, snapshot);
        buzzer.playMenuNav();
        break;
      }
      if (modeEvent == BTN_EVENT_SINGLE) {
        axisSources[wizardStep] = HID_MAPPING_SOURCE_NONE;
        axisFlags[wizardStep] = 0;
        axisCenters[wizardStep] = 0;
        advanceAxisStep(snapshot);
        buzzer.playMenuNav();
        break;
      }
      if (millis() - stateStartedMs < 250) break;
      const uint8_t source = findPushedAxis(snapshot);
      if (source == HID_MAPPING_SOURCE_NONE) break;
      const bool inverted = snapshot.axes[source] < axisRest[source];
      int32_t center = axisRest[source];
      if (wizardStep >= 4 && selectedStyle() == HID_MAPPING_LAYOUT_HOTAS) {
        // A lever or rudder rests anywhere, and both directions matter. Start
        // at the end of its travel so the whole of it is used.
        center = inverted ? snapshot.axis_max[source] : snapshot.axis_min[source];
      }
      axisSources[wizardStep] = source;
      axisCenters[wizardStep] = static_cast<uint16_t>(center);
      axisFlags[wizardStep] = inverted ? HID_MAPPING_AXIS_INVERT : 0;
      if (wizardStep >= 4) axisFlags[wizardStep] |= HID_MAPPING_AXIS_TRIGGER;
      renderAxisStep(true);
      captureFlashUntilMs = millis() + kCaptureFlashMs;
      buzzer.playMenuNav();
      break;
    }

    case WizardState::Saved:
      if (millis() - stateStartedMs >=
#if defined(ADAPT_CAP_MAPPING_EXPORT_STORE)
          (mappingExportLastStatus() == MappingExportStatus::Saved ? 1200u : 3500u)
#else
          1200u
#endif
      ) {
#if defined(ENABLE_USB2DB15_TEST_LOG)
        usb2db15TestLogTeachComplete();
#endif
        // The profile is already live (inputusb_generic_save_mapping applied
        // it and cleared needs_mapping), so closing cannot reopen the wizard
        // for this attachment; the arcade session continues from here.
        if (kRestartAfterSave) reboot();
        else cancelHidMappingWizard();
      }
      break;

    case WizardState::Failed:
      if (modeEvent == BTN_EVENT_SINGLE || resetEvent == BTN_EVENT_SINGLE) {
        cancelHidMappingWizard();
      }
      break;

    case WizardState::Idle:
    default:
      break;
  }
  return true;
}

#else

bool hidMappingWizardActive = false;
bool hidMappingWizardPending() { return false; }
bool restartHidMappingWizard(uint8_t) { return false; }
bool handleHidMappingWizard(ButtonEvent, ButtonEvent) { return false; }
void cancelHidMappingWizard() {}

#endif
