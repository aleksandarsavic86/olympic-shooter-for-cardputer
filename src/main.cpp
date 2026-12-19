#include <Arduino.h>
#include <M5Cardputer.h>
#include <math.h>

// Screen dimensions for Cardputer-Adv (240 x 135)
static constexpr int SCREEN_W = 240;
static constexpr int SCREEN_H = 135;

// Left pane: Target area (135x135 square), Right pane: Telemetry HUD (105x135)
static constexpr int TARGET_CX = 67;
static constexpr int TARGET_CY = 67;
static constexpr int MAX_TARGET_R = 63;

// Off-screen sprite for flicker-free rendering
M5Canvas canvas(&M5Cardputer.Display);

// Custom RGB565 colors
static constexpr uint16_t COL_DULL_GREEN   = 0x2A65; // Dull range green background
static constexpr uint16_t COL_TARGET_CARD  = 0xEF5B; // Warm off-white ISSF paper card
static constexpr uint16_t COL_TARGET_BLACK = 0x18E3; // Matte charcoal black (rings 7-10)
static constexpr uint16_t COL_HUD_BG       = 0x10A2; // Dark slate HUD background
static constexpr uint16_t COL_GOLD         = 0xFEA0;

enum GameState {
  STATE_SPLASH_DIKEC,
  STATE_SPLASH_CREDITS,
  STATE_SELECT_DIFFICULTY,
  STATE_SELECT_ROUNDS,
  STATE_INSTRUCTIONS,
  STATE_PLAYING,
  STATE_FINAL_SCORE
};

enum Difficulty {
  DIFF_EXPERT = 0,       // Rings 1 to 10 visible
  DIFF_INTERMEDIATE = 1, // Rings 6 to 10 zoomed
  DIFF_NOVICE = 2        // Rings 8 to 10 zoomed
};

enum ShotPhase {
  SHOT_READY,        // Waiting for trigger press, 30s clock ticking
  SHOT_LOWERING,     // Key pressed: red dot descending toward center
  SHOT_AIMING,       // Dot at center: tremor + IMU shake active, release to fire
  SHOT_FOLLOWTHROUGH // Shot fired: keep steady for 0.85s follow-through
};

GameState currentState = STATE_SPLASH_DIKEC;
Difficulty difficulty = DIFF_EXPERT;
int totalRounds = 15;
int currentRound = 1;

unsigned long stateStartTime = 0;
unsigned long roundStartTime = 0;
unsigned long holdStartTime = 0;
unsigned long shotTime = 0;

ShotPhase shotPhase = SHOT_READY;

// Aiming & Physics variables
float dotX = TARGET_CX;
float dotY = 10.0f;
float lastShotX = TARGET_CX;
float lastShotY = TARGET_CY;
bool hasLastShot = false;

float lastShotScore = 0.0f;
float cumulativeScore = 0.0f;
bool lastShotTimeout = false;
bool followThroughPenalty = false;

// IMU baseline & shake tracking
float baseAx = 0.0f, baseAy = 0.0f, baseAz = 1.0f;
float imuJitterX = 0.0f, imuJitterY = 0.0f;
float currentShakeMag = 0.0f;
float calmPeakTime = 2.5f;

// Keyboard edge-detection helpers
bool prevAnyKey = false;
bool keyJustPressed = false;
bool keyJustReleased = false;
char lastCharPressed = 0;

// -----------------------------------------------------------------------------
// Input & IMU Helpers
// -----------------------------------------------------------------------------
void updateInputs() {
  M5Cardputer.update();
  bool anyKey = M5Cardputer.Keyboard.isPressed();
  keyJustPressed = (anyKey && !prevAnyKey);
  keyJustReleased = (!anyKey && prevAnyKey);
  prevAnyKey = anyKey;

  lastCharPressed = 0;
  if (M5Cardputer.Keyboard.isChange() && anyKey) {
    Keyboard_Class::KeysState status = M5Cardputer.Keyboard.keysState();
    for (auto c : status.word) {
      lastCharPressed = c;
      break;
    }
    if (status.enter) lastCharPressed = '\n';
  }
}

void calibrateIMU() {
  float ax, ay, az;
  if (M5.Imu.getAccel(&ax, &ay, &az)) {
    baseAx = ax;
    baseAy = ay;
    baseAz = az;
  }
  imuJitterX = 0.0f;
  imuJitterY = 0.0f;
  currentShakeMag = 0.0f;
}

void updateIMU() {
  float ax, ay, az;
  if (M5.Imu.getAccel(&ax, &ay, &az)) {
    float dx = ax - baseAx;
    float dy = ay - baseAy;
    float dz = az - baseAz;
    currentShakeMag = sqrtf(dx * dx + dy * dy + dz * dz);

    // Smoothly track baseline orientation while reacting sharply to sudden tremors
    baseAx = baseAx * 0.92f + ax * 0.08f;
    baseAy = baseAy * 0.92f + ay * 0.08f;
    baseAz = baseAz * 0.92f + az * 0.08f;

    // Amplify hand shake into pixel displacement
    float sensitivity = 85.0f;
    imuJitterX = imuJitterX * 0.55f + (dx * sensitivity) * 0.45f;
    imuJitterY = imuJitterY * 0.55f + (dy * sensitivity) * 0.45f;
  }
}

// -----------------------------------------------------------------------------
// Target Geometry & Scoring (ISSF 10m Air Pistol Proportions)
// -----------------------------------------------------------------------------
float getOuterVisibleRingRadiusMM() {
  switch (difficulty) {
    case DIFF_EXPERT:       return 77.75f; // Ring 1 outer edge
    case DIFF_INTERMEDIATE: return 37.75f; // Ring 6 outer edge
    case DIFF_NOVICE:       return 21.75f; // Ring 8 outer edge
  }
  return 77.75f;
}

float ringOuterRadiusPixels(int ringNumber) {
  float ringRadiusMM = 5.75f + (10 - ringNumber) * 8.0f;
  float scale = (float)MAX_TARGET_R / getOuterVisibleRingRadiusMM();
  return ringRadiusMM * scale;
}

float calculateShotScore(float x, float y) {
  float distPx = sqrtf((x - TARGET_CX) * (x - TARGET_CX) + (y - TARGET_CY) * (y - TARGET_CY));
  float scale = (float)MAX_TARGET_R / getOuterVisibleRingRadiusMM();
  float distMM = distPx / scale;

  // Outside Ring 1 (77.75mm radius) = miss (0.0)
  if (distMM > 77.75f) return 0.0f;

  // Inside Ring 10 (5.75mm radius) -> 10.0 to 10.9
  if (distMM <= 5.75f) {
    float frac = 1.0f - (distMM / 5.75f);
    float dec = floorf(frac * 10.0f) / 10.0f;
    if (dec > 0.9f) dec = 0.9f;
    return 10.0f + dec;
  }

  // Rings 9 down to 1 (each ring width is 8.0mm)
  float offsetFromTen = distMM - 5.75f;
  int ringDrop = (int)(offsetFromTen / 8.0f);
  int baseRing = 9 - ringDrop;
  if (baseRing < 1) return 0.0f;

  float posInRing = offsetFromTen - (ringDrop * 8.0f);
  float frac = 1.0f - (posInRing / 8.0f);
  float dec = floorf(frac * 10.0f) / 10.0f;
  if (dec > 0.9f) dec = 0.9f;

  return (float)baseRing + dec;
}

// -----------------------------------------------------------------------------
// Screen 1: Stylized Portrait of Yusuf Dikec
// -----------------------------------------------------------------------------
void drawDikecSplash() {
  canvas.fillScreen(0x0861); // Deep Olympic navy

  // Subtle Olympic-inspired backdrop stripes
  canvas.fillRect(0, 12, SCREEN_W, 4, 0x04BF);
  canvas.fillRect(0, 19, SCREEN_W, 3, COL_GOLD);

  // Stylized portrait of Yusuf Dikec on the left/center
  int cx = 72;
  // White Turkish team jersey & relaxed shoulder slope (left hand in pocket)
  canvas.fillRoundRect(cx - 38, 76, 76, 60, 14, TFT_WHITE);
  canvas.fillTriangle(cx - 12, 76, cx + 12, 76, cx, 94, 0xD8E4);
  canvas.fillRect(cx - 28, 92, 8, 43, 0xD8E4);
  canvas.drawLine(cx - 20, 96, cx - 16, 134, 0xBDF7);

  // Extended right shooting arm aiming toward right
  canvas.fillRect(cx + 22, 82, 48, 13, 0xF5B5);
  // Minimalist air pistol silhouette
  canvas.fillRect(cx + 66, 77, 26, 6, 0x3186);
  canvas.fillRect(cx + 64, 81, 8, 12, 0x8A22);
  canvas.fillRect(cx + 68, 75, 4, 2, TFT_SILVER);

  // Neck & Head
  canvas.fillRect(cx - 8, 63, 16, 16, 0xE531);
  canvas.fillRoundRect(cx - 19, 28, 38, 40, 14, 0xF5B5);

  // Silver-grey cropped hair & temples
  canvas.fillRoundRect(cx - 20, 25, 40, 13, 8, 0xBDF7);
  canvas.fillRect(cx - 20, 32, 4, 16, 0x9CD3);
  canvas.fillRect(cx + 16, 32, 4, 16, 0x9CD3);

  // Signature standard prescription glasses (no blinder, no ear defenders)
  canvas.drawRect(cx - 15, 42, 13, 8, 0x2104);
  canvas.drawRect(cx + 2, 42, 13, 8, 0x2104);
  canvas.drawLine(cx - 2, 45, cx + 2, 45, 0x2104);
  // Calm, focused eyes
  canvas.fillRect(cx - 9, 45, 3, 2, TFT_BLACK);
  canvas.fillRect(cx + 7, 45, 3, 2, TFT_BLACK);

  // Nose & composed slight smirk
  canvas.drawLine(cx, 46, cx + 1, 54, 0xC46C);
  canvas.drawLine(cx - 6, 60, cx + 7, 59, 0x92A5);

  // Title typography on the right
  canvas.setTextColor(COL_GOLD);
  canvas.setTextSize(2);
  canvas.setCursor(116, 34);
  canvas.print("OLYMPIC");
  canvas.setCursor(116, 54);
  canvas.print("SHOOTER");

  canvas.setTextColor(TFT_WHITE);
  canvas.setTextSize(1);
  canvas.setCursor(118, 104);
  canvas.print("10m AIR PISTOL");
  canvas.setTextColor(0xAD75);
  canvas.setCursor(118, 116);
  canvas.print("NO GEAR. PURE CALM.");
}

// -----------------------------------------------------------------------------
// Screen 2: Credits Screen
// -----------------------------------------------------------------------------
void drawCreditsSplash() {
  canvas.fillScreen(TFT_BLACK);
  canvas.drawRoundRect(8, 8, SCREEN_W - 16, SCREEN_H - 16, 8, COL_DULL_GREEN);

  canvas.setTextDatum(MC_DATUM);
  canvas.setTextColor(COL_GOLD);
  canvas.setTextSize(2);
  canvas.drawString("Made by Maecenium", SCREEN_W / 2, 48);

  canvas.setTextColor(TFT_WHITE);
  canvas.setTextSize(1);
  canvas.drawString("dedicated to all Dikec fans", SCREEN_W / 2, 82);
  canvas.setTextDatum(TL_DATUM);
}

// -----------------------------------------------------------------------------
// Screen 3: Difficulty Selection
// -----------------------------------------------------------------------------
void drawDifficultyMenu() {
  canvas.fillScreen(0x10A2);
  canvas.setTextColor(COL_GOLD);
  canvas.setTextSize(1);
  canvas.setCursor(12, 10);
  canvas.print("SELECT DIFFICULTY LEVEL");
  canvas.drawLine(12, 22, SCREEN_W - 12, 22, 0x4208);

  const char* names[3] = {"1. EXPERT", "2. INTERMEDIATE", "3. NOVICE"};
  const char* descs[3] = {
    "Full Olympic Target (Rings 1 to 10)",
    "Zoomed Target (Rings 6 to Bullseye)",
    "Close Target (Rings 8 to Bullseye)"
  };

  for (int i = 0; i < 3; i++) {
    int y = 30 + i * 29;
    bool sel = ((int)difficulty == i);
    if (sel) {
      canvas.fillRoundRect(10, y - 3, SCREEN_W - 20, 25, 4, COL_DULL_GREEN);
      canvas.drawRoundRect(10, y - 3, SCREEN_W - 20, 25, 4, COL_GOLD);
      canvas.setTextColor(COL_GOLD);
    } else {
      canvas.setTextColor(TFT_WHITE);
    }
    canvas.setCursor(16, y);
    canvas.print(names[i]);
    canvas.setTextColor(sel ? TFT_WHITE : 0xAD75);
    canvas.setCursor(24, y + 11);
    canvas.print(descs[i]);
  }

  canvas.setTextColor(0x8410);
  canvas.setCursor(12, 121);
  canvas.print("[1-3 / Arrows] Choose   [ENTER] Confirm");
}

// -----------------------------------------------------------------------------
// Screen 4: Rounds Selection
// -----------------------------------------------------------------------------
void drawRoundsMenu() {
canvas.fillScreen(0x10A2);
canvas.setTextColor(COL_GOLD);
canvas.setTextSize(1);
canvas.setCursor(12, 10);
canvas.print("SELECT NUMBER OF ROUNDS");
canvas.drawLine(12, 22, SCREEN_W - 12, 22, 0x4208);
int options[3] = {15, 30, 60};
const char* labels[3] = {"Quick Match", "Half Final", "Full Olympic Match"};
for (int i = 0; i < 3; i++) {
int y = 34 + i * 27;
bool sel = (totalRounds == options[i]);
if (sel) {
canvas.fillRoundRect(10, y - 4, SCREEN_W - 20, 22, 4, COL_DULL_GREEN);
canvas.drawRoundRect(10, y - 4, SCREEN_W - 20, 22, 4, COL_GOLD);
canvas.setTextColor(COL_GOLD);
} else {
canvas.setTextColor(TFT_WHITE);
}
canvas.setCursor(18, y + 3);
canvas.printf("%d ROUNDS  -  %s", options[i], labels[i]);
}
canvas.setTextColor(0x8410);
canvas.setCursor(12, 121);
canvas.print("[1-3 / Arrows] Choose   [ENTER] Start");
}
// -----------------------------------------------------------------------------
// Screen 5: Gameplay Instructions
// -----------------------------------------------------------------------------
void drawInstructionsScreen() {
canvas.fillScreen(COL_DULL_GREEN);
canvas.fillRoundRect(8, 8, SCREEN_W - 16, SCREEN_H - 16, 6, 0x10A2);
canvas.drawRoundRect(8, 8, SCREEN_W - 16, SCREEN_H - 16, 6, COL_GOLD);
canvas.setTextColor(COL_GOLD);
canvas.setTextSize(1);
canvas.setCursor(16, 15);
canvas.print("RANGE BRIEFING");
canvas.setTextColor(TFT_WHITE);
canvas.setCursor(16, 31);
canvas.print("1. Press & HOLD any key to lower the");
canvas.setCursor(16, 42);
canvas.print("   red sight toward the bullseye.");
canvas.setCursor(16, 56);
canvas.print("2. RELEASE the key to fire before 30s.");
canvas.setCursor(16, 70);
canvas.print("3. Keep hands steady! Device shake and");
canvas.setCursor(16, 81);
canvas.print("   long holds increase sight tremor.");
canvas.setCursor(16, 95);
canvas.print("4. Stay calm during follow-through.");
canvas.setTextColor(COL_GOLD);
canvas.setCursor(26, 114);
canvas.print(">> CLICK ANY KEY TO START SESSION <<");
}
// -----------------------------------------------------------------------------
// Screen 6: Main Olympic Range Gameplay
// -----------------------------------------------------------------------------
void startNewRound() {
shotPhase = SHOT_READY;
roundStartTime = millis();
dotX = TARGET_CX;
dotY = 6.0f;
lastShotTimeout = false;
followThroughPenalty = false;
calibrateIMU();
}
void fireShot(bool timedOut) {
shotPhase = SHOT_FOLLOWTHROUGH;
shotTime = millis();
lastShotTimeout = timedOut;
if (timedOut) {
lastShotScore = 0.0f;
M5Cardputer.Speaker.tone(220, 250);
} else {
lastShotX = dotX;
lastShotY = dotY;
hasLastShot = true;
lastShotScore = calculateShotScore(lastShotX, lastShotY);
cumulativeScore += lastShotScore;
// Crisp air pistol pop sound
M5Cardputer.Speaker.tone(1100, 25);
delay(15);
M5Cardputer.Speaker.tone(380, 45);
}
}
void drawTargetAndSight() {
// Left side: dull green shooting range wall
canvas.fillRect(0, 0, 135, SCREEN_H, COL_DULL_GREEN);
// Target paper card backing for Expert mode
if (difficulty == DIFF_EXPERT) {
canvas.fillRect(4, 4, 127, 127, COL_TARGET_CARD);
canvas.drawRect(4, 4, 127, 127, 0x9CD3);
} else {
canvas.fillCircle(TARGET_CX, TARGET_CY, MAX_TARGET_R + 2, COL_TARGET_CARD);
}
// Draw concentric ISSF rings from outermost (1) to innermost (10)
int startRing = (difficulty == DIFF_EXPERT) ? 1 : (difficulty == DIFF_INTERMEDIATE ? 6 : 8);
for (int r = startRing; r <= 10; r++) {
int rad = (int)roundf(ringOuterRadiusPixels(r));
bool isBlackZone = (r >= 7); // Official ISSF 10m pistol black aiming mark covers rings 7-10
uint16_t fillCol = isBlackZone ? COL_TARGET_BLACK : COL_TARGET_CARD;
uint16_t lineCol = isBlackZone ? 0xCE59 : 0x3186;
canvas.fillCircle(TARGET_CX, TARGET_CY, rad, fillCol);
canvas.drawCircle(TARGET_CX, TARGET_CY, rad, lineCol);
// Ring numbers on horizontal axis for clarity
if (rad > 12 && rad < MAX_TARGET_R - 4 && r < 9) {
canvas.setTextColor(isBlackZone ? TFT_WHITE : TFT_BLACK);
canvas.setTextSize(1);
canvas.setCursor(TARGET_CX - rad + 2, TARGET_CY - 3);
canvas.printf("%d", r);
}
}
// Inner-10 (X-ring) center dot
int innerTenRad = (int)roundf((2.5f / getOuterVisibleRingRadiusMM()) * MAX_TARGET_R);
if (innerTenRad < 2) innerTenRad = 2;
canvas.drawCircle(TARGET_CX, TARGET_CY, innerTenRad, TFT_WHITE);
// Show previous bullet hole on target
if (hasLastShot) {
canvas.fillCircle((int)lastShotX, (int)lastShotY, 2, COL_GOLD);
canvas.drawCircle((int)lastShotX, (int)lastShotY, 3, TFT_BLACK);
}
// Red front-sight dot
int ix = (int)roundf(dotX);
int iy = (int)roundf(dotY);
canvas.fillCircle(ix, iy, 3, TFT_RED);
canvas.drawCircle(ix, iy, 4, TFT_WHITE);
}
void drawGameplayHUD(float remainingSec) {
int hudX = 135;
canvas.fillRect(hudX, 0, SCREEN_W - hudX, SCREEN_H, COL_HUD_BG);
canvas.drawLine(hudX, 0, hudX, SCREEN_H, 0x4208);
// Round header
canvas.setTextColor(0xAD75);
canvas.setTextSize(1);
canvas.setCursor(hudX + 6, 6);
canvas.printf("SHOT %d / %d", currentRound, totalRounds);
// Countdown Timer (30.0s -> 0.0s)
uint16_t timeCol = (remainingSec <= 5.0f) ? TFT_RED : ((remainingSec <= 10.0f) ? COL_GOLD : TFT_GREEN);
canvas.setTextColor(timeCol);
canvas.setTextSize(2);
canvas.setCursor(hudX + 6, 20);
canvas.printf("%04.1fs", remainingSec);
// Last Shot Value
canvas.setTextColor(0xAD75);
canvas.setTextSize(1);
canvas.setCursor(hudX + 6, 44);
canvas.print("LAST SHOT");
canvas.setTextColor(TFT_WHITE);
canvas.setTextSize(2);
canvas.setCursor(hudX + 6, 55);
if (lastShotTimeout) {
canvas.setTextColor(TFT_RED);
canvas.print("TIME!");
} else if (currentRound == 1 && shotPhase != SHOT_FOLLOWTHROUGH) {
canvas.print("--.-");
} else {
if (lastShotScore >= 10.0f) canvas.setTextColor(COL_GOLD);
canvas.printf("%.1f", lastShotScore);
}
// Cumulative Score
canvas.setTextColor(0xAD75);
canvas.setTextSize(1);
canvas.setCursor(hudX + 6, 78);
canvas.print("TOTAL SCORE");
canvas.setTextColor(COL_GOLD);
canvas.setTextSize(2);
canvas.setCursor(hudX + 6, 89);
canvas.printf("%.1f", cumulativeScore);
// Stability / Phase Status Indicator at bottom
canvas.setTextSize(1);
canvas.setCursor(hudX + 6, 114);
if (shotPhase == SHOT_READY) {
canvas.setTextColor(TFT_CYAN);
canvas.print("HOLD TRIGGER");
} else if (shotPhase == SHOT_LOWERING || shotPhase == SHOT_AIMING) {
if (currentShakeMag > 0.14f) {
canvas.setTextColor(TFT_RED);
canvas.print("UNSTEADY!");
} else {
canvas.setTextColor(TFT_GREEN);
canvas.print("RELEASE=FIRE");
}
} else if (shotPhase == SHOT_FOLLOWTHROUGH) {
if (followThroughPenalty) {
canvas.setTextColor(TFT_RED);
canvas.print("FLINCH -0.5!");
} else {
canvas.setTextColor(COL_GOLD);
canvas.print("FOLLOW THRU");
}
}
}
void updateAndDrawGameplay() {
  unsigned long now = millis();
  float elapsedSec = (now - roundStartTime) / 1000.0f;
  float remainingSec = 30.0f - elapsedSec;
  if (remainingSec < 0.0f) remainingSec = 0.0f;

  updateIMU();

  if (shotPhase == SHOT_READY) {
    // Dot waits at the top of the target until trigger key is pressed
    dotX = TARGET_CX + imuJitterX * 0.25f;
    dotY = 8.0f + imuJitterY * 0.25f;

    if (remainingSec <= 0.0f) {
      fireShot(true);
    } else if (keyJustPressed) {
      shotPhase = SHOT_LOWERING;
      holdStartTime = now;
      calmPeakTime = random(200, 301) / 100.0f; // <-- ADD THIS LINE (2.00s to 3.00s)
      calibrateIMU(); // Lock neutral hand posture at trigger take-up
      M5Cardputer.Speaker.tone(600, 15);
    }
  }
else if (shotPhase == SHOT_LOWERING) {
// Red dot lowers smoothly down to the center bullseye
float lowerDuration = 0.65f;
float t = (now - holdStartTime) / 1000.0f;
float progress = t / lowerDuration;
if (progress >= 1.0f) {
progress = 1.0f;
shotPhase = SHOT_AIMING;
}
float eased = 1.0f - (1.0f - progress) * (1.0f - progress);
dotX = TARGET_CX + imuJitterX * 0.6f;
dotY = 8.0f + (TARGET_CY - 8.0f) * eased + imuJitterY * 0.6f;
if (remainingSec <= 0.0f) {
fireShot(true);
} else if (keyJustReleased) {
fireShot(false);
}
}
 else if (shotPhase == SHOT_AIMING) {
    float holdSec = (now - holdStartTime) / 1000.0f;
    float aimHoldSec = holdSec - 0.65f;
    if (aimHoldSec < 0.0f) aimHoldSec = 0.0f;

    float tensionAmp = 1.0f;
    if (aimHoldSec < calmPeakTime) {
      // Phase 1: Heavy initial wobble settling down into your natural respiratory pause
      float p = 1.0f - (aimHoldSec / calmPeakTime); // 1.0 -> 0.0
      tensionAmp = 1.0f + (p * p) * 13.5f;
    } else {
      // Phase 2: Calm window passed — heartbeat & muscle fatigue build rapidly
      float overHold = aimHoldSec - calmPeakTime;
      tensionAmp = 1.0f + powf(overHold, 1.65f) * 2.4f;
      if (tensionAmp > 38.0f) tensionAmp = 38.0f;
    }

    // Subtle heartbeat thump + breathing drift
    float t = now / 1000.0f;
    float oscX = sinf(t * 4.8f) * tensionAmp * 0.65f + cosf(t * 11.7f) * tensionAmp * 0.35f;
    float oscY = cosf(t * 4.1f) * tensionAmp * 0.65f + sinf(t * 13.1f) * tensionAmp * 0.35f;

    // Combine breathing/heartbeat oscillation with real-time Cardputer accelerometer shake
    dotX = TARGET_CX + oscX + imuJitterX;
    dotY = TARGET_CY + oscY + imuJitterY;

    if (remainingSec <= 0.0f) {
      fireShot(true);
    } else if (keyJustReleased) {
      fireShot(false);
    }
  }
else if (shotPhase == SHOT_FOLLOWTHROUGH) {
// Check if player jerks or shakes the Cardputer during the 0.85s follow-through window
if (!lastShotTimeout && !followThroughPenalty && currentShakeMag > 0.28f) {
followThroughPenalty = true;
float penalty = (lastShotScore >= 0.5f) ? 0.5f : lastShotScore;
lastShotScore -= penalty;
cumulativeScore -= penalty;
M5Cardputer.Speaker.tone(180, 160);
}
if (now - shotTime >= 850) {
if (currentRound >= totalRounds) {
currentState = STATE_FINAL_SCORE;
M5Cardputer.Speaker.tone(880, 120);
delay(130);
M5Cardputer.Speaker.tone(1175, 220);
} else {
currentRound++;
startNewRound();
}
}
}
drawTargetAndSight();
drawGameplayHUD(remainingSec);
}
// -----------------------------------------------------------------------------
// Screen 7: Final Score Summary
// -----------------------------------------------------------------------------
void drawFinalScoreScreen() {
canvas.fillScreen(0x0861);
canvas.drawRoundRect(8, 8, SCREEN_W - 16, SCREEN_H - 16, 8, COL_GOLD);
canvas.setTextDatum(MC_DATUM);
canvas.setTextColor(COL_GOLD);
canvas.setTextSize(2);
canvas.drawString("MATCH COMPLETE", SCREEN_W / 2, 26);
float maxPossible = totalRounds * 10.9f;
float avgShot = cumulativeScore / (float)totalRounds;
canvas.setTextColor(TFT_WHITE);
canvas.setTextSize(1);
const char* diffNames[3] = {"EXPERT", "INTERMEDIATE", "NOVICE"};
canvas.drawString(String(diffNames[difficulty]) + "  |  " + String(totalRounds) + " SHOTS", SCREEN_W / 2, 46);
canvas.setTextColor(COL_GOLD);
canvas.setTextSize(3);
char buf[32];
snprintf(buf, sizeof(buf), "%.1f", cumulativeScore);
canvas.drawString(buf, SCREEN_W / 2, 74);
canvas.setTextColor(0xAD75);
canvas.setTextSize(1);
snprintf(buf, sizeof(buf), "Max: %.1f  |  Avg: %.2f / shot", maxPossible, avgShot);
canvas.drawString(buf, SCREEN_W / 2, 98);
canvas.setTextColor(TFT_CYAN);
canvas.drawString("Press ENTER to play again", SCREEN_W / 2, 117);
canvas.setTextDatum(TL_DATUM);
}
// -----------------------------------------------------------------------------
// Setup & Main Loop
// -----------------------------------------------------------------------------
void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);
  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Display.setBrightness(180);

  canvas.setColorDepth(8);
  canvas.createSprite(SCREEN_W, SCREEN_H);
  stateStartTime = millis();
}

void loop() {
updateInputs();
unsigned long now = millis();
switch (currentState) {
case STATE_SPLASH_DIKEC:
drawDikecSplash();
if (now - stateStartTime >= 2000) {
currentState = STATE_SPLASH_CREDITS;
stateStartTime = now;
}
break;
case STATE_SPLASH_CREDITS:
drawCreditsSplash();
if (now - stateStartTime >= 2000) {
currentState = STATE_SELECT_DIFFICULTY;
}
break;
case STATE_SELECT_DIFFICULTY:
if (lastCharPressed == '1') difficulty = DIFF_EXPERT;
else if (lastCharPressed == '2') difficulty = DIFF_INTERMEDIATE;
else if (lastCharPressed == '3') difficulty = DIFF_NOVICE;
else if (lastCharPressed == ';' || lastCharPressed == ',') {
difficulty = (Difficulty)(((int)difficulty + 2) % 3);
} else if (lastCharPressed == '.' || lastCharPressed == '/') {
difficulty = (Difficulty)(((int)difficulty + 1) % 3);
} else if (lastCharPressed == '\n' || lastCharPressed == ' ') {
M5Cardputer.Speaker.tone(800, 30);
currentState = STATE_SELECT_ROUNDS;
}
drawDifficultyMenu();
break;
case STATE_SELECT_ROUNDS:
if (lastCharPressed == '1') totalRounds = 15;
else if (lastCharPressed == '2') totalRounds = 30;
else if (lastCharPressed == '3') totalRounds = 60;
else if (lastCharPressed == ';' || lastCharPressed == ',') {
totalRounds = (totalRounds == 15) ? 60 : (totalRounds == 30 ? 15 : 30);
} else if (lastCharPressed == '.' || lastCharPressed == '/') {
totalRounds = (totalRounds == 15) ? 30 : (totalRounds == 30 ? 60 : 15);
} else if (lastCharPressed == '\n' || lastCharPressed == ' ') {
M5Cardputer.Speaker.tone(800, 30);
currentState = STATE_INSTRUCTIONS;
}
drawRoundsMenu();
break;
case STATE_INSTRUCTIONS:
drawInstructionsScreen();
if (keyJustPressed) {
M5Cardputer.Speaker.tone(1000, 40);
currentRound = 1;
cumulativeScore = 0.0f;
lastShotScore = 0.0f;
hasLastShot = false;
currentState = STATE_PLAYING;
startNewRound();
}
break;
case STATE_PLAYING:
updateAndDrawGameplay();
break;
case STATE_FINAL_SCORE:
drawFinalScoreScreen();
if (lastCharPressed == '\n' || lastCharPressed == ' ') {
currentState = STATE_SELECT_DIFFICULTY;
}
break;
}
canvas.pushSprite(0, 0);
delay(16); // ~60 FPS
}
