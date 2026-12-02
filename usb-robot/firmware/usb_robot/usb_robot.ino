// USB Switcher Robot firmware
//
// Hardware: Arduino Uno + PCA9685-based 12-bit PWM/servo shield (I2C).
//   X axis servo (between ports)  -> shield channel 0
//   Y axis servo (plug in / out)  -> shield channel 1
//
// Serial: 115200 baud, any line ending. Type 'h' for help.
//
// Main commands:
//   c0, c1   connect to USB port 0 / 1
//   t        toggle to the other port
//   d        disconnect (retract the plug)
//   s        status
//   m        config menu (set port positions)
//   h, ?     help
//
// Replies start with "ok" or "err" so a host script can parse them.
//
// Positions are servo pulse widths in microseconds, stored in EEPROM.
// The last connected port is also stored, so a reset (e.g. opening the
// serial port, which resets an Uno) puts the plug back where it was
// instead of unplugging it.

#include <Wire.h>
#include <EEPROM.h>

// ---------------------------------------------------------------- settings

const uint8_t  PCA_ADDR      = 0x40;        // shield I2C address
const uint32_t PCA_OSC_KHZ   = 25000;       // PCA9685 internal oscillator
const uint8_t  PCA_PRESCALE  = 121;         // 25MHz / (4096 * 50Hz) - 1

const uint8_t  CH_X = 0;                    // X servo channel
const uint8_t  CH_Y = 1;                    // Y servo channel

const uint8_t  NUM_PORTS = 2;

// Clamp for every pulse: guards against typos. The servo's own end stop
// is the real limit; if it buzzes or stops moving, back off.
const uint16_t SERVO_MIN_US = 100;
const uint16_t SERVO_MAX_US = 3000;

// Motion ramp: the pulse moves this many us every STEP_MS.
const uint16_t STEP_MS      = 20;
const uint16_t X_STEP_US    = 40;           // ~1700us port-to-port in ~0.9s
const uint16_t Y_STEP_US    = 15;           // ~570us stroke in ~0.8s (gentle plug-in)
const uint16_t SETTLE_MS    = 250;          // wait after each axis move

// Defaults before calibration. Y in == Y out, so an uncalibrated
// machine never plunges the plug.
const uint16_t DEF_PORT_X[NUM_PORTS] = { 700, 2300 };
const uint16_t DEF_Y_OUT = 1500;
const uint16_t DEF_Y_IN  = 1500;

const uint16_t DEF_JOG_STEP = 10;

// ------------------------------------------------------------ config/EEPROM

const uint16_t CFG_MAGIC = 0x5552;          // 'UR'; change to force defaults
const uint8_t  PORT_NONE = 0xFF;

struct Config {
  uint16_t magic;
  uint16_t portX[NUM_PORTS];
  uint16_t portYIn[NUM_PORTS];
  uint16_t yOut;
  uint8_t  calibrated;                      // bit n = port n saved, bit 7 = y out saved
  uint8_t  lastPort;                        // PORT_NONE = disconnected
};

Config cfg;

void setDefaults() {
  cfg.magic = CFG_MAGIC;
  for (uint8_t i = 0; i < NUM_PORTS; i++) {
    cfg.portX[i] = DEF_PORT_X[i];
    cfg.portYIn[i] = DEF_Y_IN;
  }
  cfg.yOut = DEF_Y_OUT;
  cfg.calibrated = 0;
  cfg.lastPort = PORT_NONE;
}

uint16_t limitUs(uint16_t us) {
  if (us < SERVO_MIN_US) return SERVO_MIN_US;
  if (us > SERVO_MAX_US) return SERVO_MAX_US;
  return us;
}

// A bad magic means blank/foreign EEPROM: use defaults. Otherwise keep the
// calibration and only pull any out-of-range value back inside the limits.
void loadConfig() {
  EEPROM.get(0, cfg);
  if (cfg.magic != CFG_MAGIC) { setDefaults(); return; }
  cfg.yOut = limitUs(cfg.yOut);
  for (uint8_t i = 0; i < NUM_PORTS; i++) {
    cfg.portX[i] = limitUs(cfg.portX[i]);
    cfg.portYIn[i] = limitUs(cfg.portYIn[i]);
  }
  if (cfg.lastPort >= NUM_PORTS) cfg.lastPort = PORT_NONE;
}

// EEPROM.put only rewrites bytes that changed, so this is cheap on wear.
void saveConfig() { EEPROM.put(0, cfg); }

void setLastPort(uint8_t p) {
  if (cfg.lastPort != p) {
    cfg.lastPort = p;
    saveConfig();
  }
}

bool fullyCalibrated() {
  uint8_t need = 0x80;
  for (uint8_t i = 0; i < NUM_PORTS; i++) need |= (1 << i);
  return (cfg.calibrated & need) == need;
}

// ---------------------------------------------------------------- PCA9685

const uint8_t PCA_MODE1    = 0x00;
const uint8_t PCA_LED0_ON  = 0x06;
const uint8_t PCA_PRESCALE_REG = 0xFE;

bool pcaWrite8(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

bool pcaBegin() {
  Wire.begin();
  Wire.beginTransmission(PCA_ADDR);
  if (Wire.endTransmission() != 0) return false;
  pcaWrite8(PCA_MODE1, 0x10);               // sleep (needed to set prescale)
  pcaWrite8(PCA_PRESCALE_REG, PCA_PRESCALE);
  pcaWrite8(PCA_MODE1, 0x20);               // wake, register auto-increment
  delay(1);
  pcaWrite8(PCA_MODE1, 0xA0);               // restart + auto-increment
  return true;
}

void pcaSetPulseUs(uint8_t ch, uint16_t us) {
  // ticks = us / (period / 4096), period = (prescale+1) * 4096 / osc
  uint32_t ticks = (uint32_t)us * PCA_OSC_KHZ / ((uint32_t)(PCA_PRESCALE + 1) * 1000UL);
  if (ticks > 4095) ticks = 4095;
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(PCA_LED0_ON + 4 * ch);
  Wire.write(0);                            // ON  low
  Wire.write(0);                            // ON  high
  Wire.write(ticks & 0xFF);                 // OFF low
  Wire.write(ticks >> 8);                   // OFF high
  Wire.endTransmission();
}

void i2cScan() {
  Serial.print(F("I2C devices found:"));
  uint8_t n = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      Serial.print(F(" 0x"));
      Serial.print(a, HEX);
      n++;
    }
  }
  if (!n) Serial.print(F(" none"));
  Serial.println();
}

// ---------------------------------------------------------------- motion

uint16_t curX, curY;                        // last commanded pulse (us)

uint16_t clampUs(long us) {
  if (us < SERVO_MIN_US) return SERVO_MIN_US;
  if (us > SERVO_MAX_US) return SERVO_MAX_US;
  return (uint16_t)us;
}

void writeX(long us) { curX = clampUs(us); pcaSetPulseUs(CH_X, curX); }
void writeY(long us) { curY = clampUs(us); pcaSetPulseUs(CH_Y, curY); }

// Ramp one axis to target, blocking.
void rampAxis(bool isX, long targetUs, uint16_t stepUs) {
  uint16_t target = clampUs(targetUs);
  uint16_t &cur = isX ? curX : curY;
  if (cur == target) return;
  while (cur != target) {
    uint16_t next;
    if (cur < target) next = (target - cur > stepUs) ? cur + stepUs : target;
    else              next = (cur - target > stepUs) ? cur - stepUs : target;
    if (isX) writeX(next); else writeY(next);
    delay(STEP_MS);
  }
  delay(SETTLE_MS);
}

void moveX(long us) { rampAxis(true,  us, X_STEP_US); }
void moveY(long us) { rampAxis(false, us, Y_STEP_US); }

void retract() { moveY(cfg.yOut); }

void goToPort(uint8_t p) {
  retract();                                // never move X with the plug in
  moveX(cfg.portX[p]);
  moveY(cfg.portYIn[p]);
}

// ---------------------------------------------------------------- serial I/O

enum Mode { MODE_MAIN, MODE_MENU, MODE_JOG };
Mode mode = MODE_MAIN;

const uint8_t JOG_RETRACT = 0xFE;           // jog target: retracted Y
uint8_t  jogTarget;
uint16_t jogStep = DEF_JOG_STEP;

const uint8_t LINE_MAX = 24;
char line[LINE_MAX + 1];
uint8_t lineLen = 0;
bool lastWasCR = false;

void prompt() {
  switch (mode) {
    case MODE_MAIN: Serial.print(F("> ")); break;
    case MODE_MENU: Serial.print(F("cfg> ")); break;
    case MODE_JOG:  Serial.print(F("jog> ")); break;
  }
}

void printPos() {
  Serial.print(F("X="));
  Serial.print(curX);
  Serial.print(F(" Y="));
  Serial.print(curY);
}

// Parse an unsigned decimal number; false if empty or non-digit.
bool parseNum(const char *s, long &out) {
  if (!*s) return false;
  long v = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9') return false;
    v = v * 10 + (*s - '0');
    if (v > 100000) return false;
  }
  out = v;
  return true;
}

// ---------------------------------------------------------------- main mode

void helpMain() {
  Serial.println(F("USB robot commands:"));
  for (uint8_t i = 0; i < NUM_PORTS; i++) {
    Serial.print(F("  c"));
    Serial.print(i);
    Serial.print(F("   connect to USB port "));
    Serial.println(i);
  }
  Serial.println(F("  t    toggle to the other port"));
  Serial.println(F("  d    disconnect (retract plug)"));
  Serial.println(F("  s    status"));
  Serial.println(F("  m    config menu (set port positions)"));
  Serial.println(F("  h    this help"));
}

void printStatus() {
  Serial.print(F("ok "));
  if (cfg.lastPort == PORT_NONE) Serial.print(F("disconnected"));
  else { Serial.print(F("connected port ")); Serial.print(cfg.lastPort); }
  Serial.print(F(" ("));
  printPos();
  Serial.println(F(")"));
  if (!fullyCalibrated())
    Serial.println(F("warning: not fully calibrated, type 'm'"));
}

void connectPort(uint8_t p) {
  if (cfg.lastPort == p && curX == cfg.portX[p] && curY == cfg.portYIn[p]) {
    Serial.print(F("ok already on port "));
    Serial.println(p);
    return;
  }
  setLastPort(PORT_NONE);                   // in case of reset mid-move
  goToPort(p);
  setLastPort(p);
  Serial.print(F("ok connected port "));
  Serial.println(p);
}

void handleMain(const char *cmd) {
  if (cmd[0] == 'c' && cmd[1] >= '0' && cmd[1] < '0' + NUM_PORTS && !cmd[2]) {
    connectPort(cmd[1] - '0');
  } else if (!strcmp(cmd, "t")) {
    uint8_t p = (cfg.lastPort == PORT_NONE) ? 0 : (cfg.lastPort + 1) % NUM_PORTS;
    connectPort(p);
  } else if (!strcmp(cmd, "d")) {
    setLastPort(PORT_NONE);
    retract();
    Serial.println(F("ok disconnected"));
  } else if (!strcmp(cmd, "s")) {
    printStatus();
  } else if (!strcmp(cmd, "m")) {
    mode = MODE_MENU;
    helpMenu();
  } else if (!strcmp(cmd, "h") || !strcmp(cmd, "?")) {
    helpMain();
  } else {
    Serial.println(F("err unknown command, type 'h'"));
  }
}

// ---------------------------------------------------------------- config menu

void helpMenu() {
  Serial.println(F("Config menu:"));
  for (uint8_t i = 0; i < NUM_PORTS; i++) {
    Serial.print(F("  "));
    Serial.print(i);
    Serial.print(F("      set port "));
    Serial.print(i);
    Serial.println(F(" position (X + plugged-in Y)"));
  }
  Serial.println(F("  r      set retracted Y (do this first)"));
  Serial.println(F("  l      list saved settings"));
  Serial.println(F("  reset  restore defaults"));
  Serial.println(F("  q      back to main"));
}

void listSettings() {
  for (uint8_t i = 0; i < NUM_PORTS; i++) {
    Serial.print(F("  port "));
    Serial.print(i);
    Serial.print(F(": X="));
    Serial.print(cfg.portX[i]);
    Serial.print(F(" Y="));
    Serial.print(cfg.portYIn[i]);
    Serial.println((cfg.calibrated & (1 << i)) ? F("") : F("  (default)"));
  }
  Serial.print(F("  retracted: Y="));
  Serial.print(cfg.yOut);
  Serial.println((cfg.calibrated & 0x80) ? F("") : F("  (default)"));
}

void startJog(uint8_t target) {
  jogTarget = target;
  mode = MODE_JOG;
  if (target == JOG_RETRACT) {
    Serial.println(F("Set retracted Y: move Y until the plug clears the ports."));
  } else {
    setLastPort(PORT_NONE);
    retract();
    moveX(cfg.portX[target]);
    Serial.print(F("Set port "));
    Serial.print(target);
    Serial.println(F(": centre X on the port, then move Y in until the magnets snap."));
    Serial.print(F("Saved plug-in Y for this port: "));
    Serial.print(cfg.portYIn[target]);
    Serial.print(F(" (type y"));
    Serial.print(cfg.portYIn[target]);
    Serial.println(F(" to go there)"));
  }
  helpJog();
}

void handleMenu(const char *cmd) {
  if (cmd[0] >= '0' && cmd[0] < '0' + NUM_PORTS && !cmd[1]) {
    startJog(cmd[0] - '0');
  } else if (!strcmp(cmd, "r")) {
    startJog(JOG_RETRACT);
  } else if (!strcmp(cmd, "l")) {
    listSettings();
  } else if (!strcmp(cmd, "reset")) {
    setDefaults();                          // also sets lastPort = none
    saveConfig();
    retract();
    Serial.println(F("ok defaults restored"));
  } else if (!strcmp(cmd, "q")) {
    mode = MODE_MAIN;
    Serial.println(F("ok back to main ('h' for help)"));
  } else if (!strcmp(cmd, "h") || !strcmp(cmd, "?")) {
    helpMenu();
  } else {
    Serial.println(F("err unknown option, type 'h'"));
  }
}

// ---------------------------------------------------------------- jog mode

void helpJog() {
  Serial.println(F("Jog commands:"));
  Serial.println(F("  a / d    X - / + one step   (repeat: 'ddd' = 3 steps)"));
  Serial.println(F("  w / s    Y toward / away from towers (repeat: 'www' = 3 steps)"));
  Serial.println(F("  x1500    X to 1500us        (y1500 for Y)"));
  Serial.println(F("  n5       step size 5us      (~0.45 deg, ~0.18mm)"));
  Serial.println(F("  p        show position"));
  Serial.println(F("  save     save and go back to the menu"));
  Serial.println(F("  q        cancel (retract, nothing saved)"));
  Serial.print(F("Step "));
  Serial.print(jogStep);
  Serial.print(F("us, now "));
  printPos();
  Serial.println();
}

void jogSave() {
  if (jogTarget == JOG_RETRACT) {
    cfg.yOut = curY;
    cfg.calibrated |= 0x80;
    saveConfig();
    Serial.print(F("ok retracted Y="));
    Serial.println(curY);
  } else {
    cfg.portX[jogTarget] = curX;
    cfg.portYIn[jogTarget] = curY;
    cfg.calibrated |= (1 << jogTarget);
    saveConfig();
    setLastPort(jogTarget);                 // plug is in this port right now
    Serial.print(F("ok port "));
    Serial.print(jogTarget);
    Serial.print(F(" "));
    printPos();
    Serial.println();
  }
  mode = MODE_MENU;
}

void handleJog(const char *cmd) {
  long v;
  if (!strcmp(cmd, "save")) {
    jogSave();
  } else if (!strcmp(cmd, "q")) {
    retract();
    setLastPort(PORT_NONE);
    mode = MODE_MENU;
    Serial.println(F("ok cancelled"));
  } else if (!strcmp(cmd, "p")) {
    Serial.print(F("ok "));
    printPos();
    Serial.println();
  } else if (!strcmp(cmd, "h") || !strcmp(cmd, "?")) {
    helpJog();
  } else if (cmd[0] == 'n' && parseNum(cmd + 1, v) && v >= 1 && v <= 500) {
    jogStep = v;
    Serial.print(F("ok step "));
    Serial.println(jogStep);
  } else if (cmd[0] == 'x' && parseNum(cmd + 1, v)) {
    moveX(v);
    Serial.print(F("ok "));
    printPos();
    Serial.println();
  } else if (cmd[0] == 'y' && parseNum(cmd + 1, v)) {
    moveY(v);
    Serial.print(F("ok "));
    printPos();
    Serial.println();
  } else if (strspn(cmd, "adsw") == strlen(cmd)) {
    for (const char *c = cmd; *c; c++) {
      switch (*c) {
        case 'a': writeX((long)curX - jogStep); break;
        case 'd': writeX((long)curX + jogStep); break;
        case 'w': writeY((long)curY - jogStep); break;  // toward towers
        case 's': writeY((long)curY + jogStep); break;  // away from towers
      }
      delay(STEP_MS);
    }
    Serial.print(F("ok "));
    printPos();
    Serial.println();
  } else {
    Serial.println(F("err unknown jog command, type 'h'"));
  }
}

// ---------------------------------------------------------------- setup/loop

void handleLine(char *cmd) {
  for (char *c = cmd; *c; c++)
    if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
  switch (mode) {
    case MODE_MAIN: handleMain(cmd); break;
    case MODE_MENU: handleMenu(cmd); break;
    case MODE_JOG:  handleJog(cmd); break;
  }
}

void setup() {
  Serial.begin(115200);
  loadConfig();

  if (!pcaBegin()) {
    Serial.print(F("err no servo shield at 0x"));
    Serial.println(PCA_ADDR, HEX);
    i2cScan();
    Serial.println(F("Fix PCA_ADDR in the sketch, or check the shield is seated."));
    while (true) {}
  }

  // Restore the last pose without ramping: the servos should already be
  // there, so this holds the plug in place across a reset.
  if (cfg.lastPort != PORT_NONE) {
    writeX(cfg.portX[cfg.lastPort]);
    writeY(cfg.portYIn[cfg.lastPort]);
  } else {
    writeY(cfg.yOut);                       // retract first
    delay(500);
    writeX(cfg.portX[0]);
  }

  Serial.println();
  Serial.println(F("USB robot ready. Type 'h' for help."));
  printStatus();
  prompt();
}

void loop() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' && lastWasCR) { lastWasCR = false; continue; }  // CRLF
    lastWasCR = (c == '\r');
    if (c == '\r' || c == '\n') {
      Serial.println();
      line[lineLen] = 0;
      // trim spaces
      char *s = line;
      while (*s == ' ') s++;
      char *e = s + strlen(s);
      while (e > s && e[-1] == ' ') *--e = 0;
      if (*s) handleLine(s);
      lineLen = 0;
      prompt();
    } else if (c == 8 || c == 127) {        // backspace in a terminal
      if (lineLen) { lineLen--; Serial.print(F("\b \b")); }
    } else if (lineLen < LINE_MAX && c >= ' ') {
      line[lineLen++] = c;
      Serial.print(c);                      // echo for terminals and Serial Monitor
    }
  }
}
