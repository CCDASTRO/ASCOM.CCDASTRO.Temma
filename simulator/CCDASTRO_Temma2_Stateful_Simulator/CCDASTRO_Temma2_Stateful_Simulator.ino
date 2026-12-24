/*
  CCDASTRO Temma 2 Stateful Simulator for Arduino Mega 2560 USB Serial

  Temma port: Serial (the Mega USB/programming connector), 19200 baud,
  8 data bits, EVEN parity, 1 stop bit.
  Commands and replies use CRLF.

  This USB-only build deliberately has no debug output. Select the Mega's
  USB COM port in the ASCOM driver and do not open Arduino Serial Monitor
  while the driver is connected.

  DTR resets a Mega when its USB COM port is opened. To keep the existing
  Temma driver compatible, this simulator sends one delayed E-coordinate
  reply after boot only when it has received no command. This is a
  simulator-only connection handshake, not a Temma protocol feature.

  This simulator follows the supplied CCDASTRO ASCOM driver:
    E                 coordinate query -> EHHMMtt+DDMMt[pier][hemisphere]
    P HHMMtt+DDMMt    GOTO             -> R0 (or R1/R2/R3/R4/R5)
    D HHMMtt+DDMMt    sync             -> R0 acknowledgement
    PS / M@           stop             -> no reply
    STN-OFF / STN-ON  tracking enabled/disabled (Temma naming) -> echoed reply
    T, I, Z, PT       initialization   -> no reply

  ASCOM Park and Unpark are driver-side state only; this protocol has no
  dedicated park command. A driver Park produces PS then STN-ON.
  (For Temma, STN-ON disables tracking and STN-OFF enables it.)
*/

#include <Arduino.h>
#include <math.h>

static const uint32_t TEMMA_BAUD = 19200;
static const unsigned long STARTUP_HANDSHAKE_DELAY_MS = 750;
// Reproduce the reported Temma2 Jr directional-command watchdog.
static const unsigned long DIRECTION_TIMEOUT_MS = 2000;

enum MountMode { MODE_UNINITIALIZED, MODE_IDLE, MODE_TRACKING, MODE_SLEWING,
                 MODE_MANUAL, MODE_STANDBY };
enum ManualDirection { MANUAL_NONE, MANUAL_NORTH, MANUAL_SOUTH,
                       MANUAL_EAST, MANUAL_WEST };

double currentRAHours = 10.0;
double currentDecDeg = 20.0;
double targetRAHours = currentRAHours;
double targetDecDeg = currentDecDeg;
double siteLatitudeDeg = 0.0;
String lastLST = "000000";

bool trackingEnabled = true;
bool highSpeed = true;
char pierSideChar = 'E';
char hemisphereChar = 'H';
MountMode mountMode = MODE_TRACKING;
ManualDirection raDirection = MANUAL_NONE;
ManualDirection decDirection = MANUAL_NONE;
unsigned long lastRaDirectionMs = 0;
unsigned long lastDecDirectionMs = 0;
bool manualHighSpeed = false;
int raAxisRatePercent = 100;
int decAxisRatePercent = 100;
long lunarRARate = 0;
long lunarDecRate = 0;
String inputLine;
unsigned long lastMotionUpdate = 0;
bool commandReceivedSinceBoot = false;
bool startupHandshakeReplySent = false;

double normalizeRA(double value) {
  while (value < 0.0) value += 24.0;
  while (value >= 24.0) value -= 24.0;
  return value;
}

double shortestRADelta(double from, double to) {
  double delta = normalizeRA(to) - normalizeRA(from);
  if (delta > 12.0) delta -= 24.0;
  if (delta < -12.0) delta += 24.0;
  return delta;
}

void sendReply(const String &reply) {
  Serial.print(reply);
  Serial.print("\r\n");
}

String formatRA(double raHours) {
  // Temma uses HHMMtt: tt is hundredths of a minute, not seconds.
  long hundredths = lround(normalizeRA(raHours) * 6000.0);
  hundredths %= 144000L;
  int hours = hundredths / 6000L;
  int minutes = (hundredths % 6000L) / 100L;
  int hundredthMinute = hundredths % 100L;
  char buffer[7];
  snprintf(buffer, sizeof(buffer), "%02d%02d%02d", hours, minutes, hundredthMinute);
  return String(buffer);
}

String formatDec(double decDegrees) {
  char sign = decDegrees < 0.0 ? '-' : '+';
  double absoluteDec = fabs(decDegrees);
  int degrees = (int)floor(absoluteDec);
  double minuteValue = (absoluteDec - degrees) * 60.0;
  int minutes = (int)floor(minuteValue);
  int tenths = (int)lround((minuteValue - minutes) * 10.0);
  if (tenths == 10) { tenths = 0; ++minutes; }
  if (minutes == 60) { minutes = 0; ++degrees; }
  if (degrees >= 90) { degrees = 89; minutes = 59; tenths = 9; }
  char buffer[7];
  snprintf(buffer, sizeof(buffer), "%c%02d%02d%d", sign, degrees, minutes, tenths);
  return String(buffer);
}

void sendCoordinates() {
  sendReply(String("E") + formatRA(currentRAHours) + formatDec(currentDecDeg) +
            pierSideChar + hemisphereChar);
}

bool isDigitRange(const String &text, int start, int count) {
  if (text.length() < start + count) return false;
  for (int i = start; i < start + count; ++i) if (!isDigit(text[i])) return false;
  return true;
}

bool parseRA(const String &text, int start, double &raHours) {
  if (!isDigitRange(text, start, 6)) return false;
  int hours = text.substring(start, start + 2).toInt();
  int minutes = text.substring(start + 2, start + 4).toInt();
  int hundredths = text.substring(start + 4, start + 6).toInt();
  if (hours > 23 || minutes > 59 || hundredths > 99) return false;
  raHours = hours + minutes / 60.0 + hundredths / 6000.0;
  return true;
}

bool parseDec(const String &text, int start, double &decDegrees) {
  if (text.length() < start + 6) return false;
  char sign = text[start];
  if (sign != '+' && sign != '-' && sign != ' ') return false;
  if (!isDigitRange(text, start + 1, 5)) return false;
  int degrees = text.substring(start + 1, start + 3).toInt();
  int minutes = text.substring(start + 3, start + 5).toInt();
  int tenths = text.substring(start + 5, start + 6).toInt();
  if (degrees > 90 || minutes > 59 || tenths > 9 || (degrees == 90 && (minutes || tenths))) return false;
  decDegrees = degrees + minutes / 60.0 + tenths / 600.0;
  if (sign == '-') decDegrees = -decDegrees;
  return true;
}

bool parseCoordinates(const String &command, double &ra, double &dec) {
  return command.length() == 13 && parseRA(command, 1, ra) && parseDec(command, 7, dec);
}

void stopMotion() {
  if (mountMode == MODE_SLEWING || mountMode == MODE_MANUAL) {
    mountMode = trackingEnabled ? MODE_TRACKING : MODE_IDLE;
  }
  raDirection = decDirection = MANUAL_NONE;
}

void updateMotion() {
  unsigned long now = millis();
  if (lastMotionUpdate == 0) { lastMotionUpdate = now; return; }
  double seconds = (now - lastMotionUpdate) / 1000.0;
  lastMotionUpdate = now;

  if (mountMode == MODE_SLEWING) {
    const double raRate = highSpeed ? 1.5 : 0.35;       // hours per second
    const double decRate = highSpeed ? 20.0 : 5.0;      // degrees per second
    double raDelta = shortestRADelta(currentRAHours, targetRAHours);
    double decDelta = targetDecDeg - currentDecDeg;
    double raStep = raRate * seconds;
    double decStep = decRate * seconds;
    currentRAHours = fabs(raDelta) <= raStep ? targetRAHours :
                     normalizeRA(currentRAHours + (raDelta > 0 ? raStep : -raStep));
    currentDecDeg = fabs(decDelta) <= decStep ? targetDecDeg :
                    currentDecDeg + (decDelta > 0 ? decStep : -decStep);
    if (fabs(shortestRADelta(currentRAHours, targetRAHours)) < 0.00017 &&
        fabs(currentDecDeg - targetDecDeg) < 0.0017) {
      currentRAHours = targetRAHours;
      currentDecDeg = targetDecDeg;
      mountMode = trackingEnabled ? MODE_TRACKING : MODE_IDLE;
    }
  } else if (mountMode == MODE_MANUAL) {
    const double rate = manualHighSpeed ? 2.0 : 0.12;
    if (now - lastRaDirectionMs >= DIRECTION_TIMEOUT_MS) raDirection = MANUAL_NONE;
    if (now - lastDecDirectionMs >= DIRECTION_TIMEOUT_MS) decDirection = MANUAL_NONE;
    if (decDirection == MANUAL_NORTH) currentDecDeg = min(89.999, currentDecDeg + rate * seconds);
    if (decDirection == MANUAL_SOUTH) currentDecDeg = max(-89.999, currentDecDeg - rate * seconds);
    if (raDirection == MANUAL_EAST) currentRAHours = normalizeRA(currentRAHours + rate * seconds / 15.0);
    if (raDirection == MANUAL_WEST) currentRAHours = normalizeRA(currentRAHours - rate * seconds / 15.0);
    if (raDirection == MANUAL_NONE && decDirection == MANUAL_NONE) stopMotion();
  }
}

void setManualMotion(uint8_t bits) {
  const unsigned long now = millis();
  if (bits & 0x06) {
    raDirection = (bits & 0x04) ? MANUAL_EAST : MANUAL_WEST;
    lastRaDirectionMs = now;
  }
  if (bits & 0x18) {
    decDirection = (bits & 0x08) ? MANUAL_NORTH : MANUAL_SOUTH;
    lastDecDirectionMs = now;
  }
  manualHighSpeed = (bits & 1) != 0;
  mountMode = MODE_MANUAL;
}

void handleCommand(String command) {
  command.trim();
  if (!command.length()) return;

  if (command == "E") { sendCoordinates(); return; }

  // GOTO is P and must provide one R status response.
  if (command.startsWith("P") && command != "PS" && command != "PT") {
    double ra, dec;
    if (command.length() > 13) { sendReply("R3"); return; }
    if (!parseRA(command, 1, ra)) { sendReply("R1"); return; }
    if (!parseDec(command, 7, dec)) { sendReply("R2"); return; }
    if (mountMode == MODE_STANDBY) { sendReply("R5"); return; }
    // Horizon calculations need site time/location; accept all valid celestial targets.
    targetRAHours = ra;
    targetDecDeg = dec;
    mountMode = MODE_SLEWING;
    sendReply("R0");
    return;
  }

  // Real Temma controllers acknowledge a valid D position sync with R0.
  if (command.startsWith("D")) {
    double ra, dec;
    if (parseCoordinates(command, ra, dec)) {
      currentRAHours = targetRAHours = ra;
      currentDecDeg = targetDecDeg = dec;
      stopMotion();
      mountMode = trackingEnabled ? MODE_TRACKING : MODE_IDLE;
      sendReply("R0");
    }
    return;
  }

  if (command == "PS" || command == "M@") { stopMotion(); return; }
  if (command == "PT") { pierSideChar = pierSideChar == 'E' ? 'W' : 'E'; return; }
  if (command == "Z") { mountMode = MODE_UNINITIALIZED; return; }
  if (command.startsWith("T")) { lastLST = command.substring(1); return; }
  if (command.startsWith("I")) { double ignored; if (parseDec(command, 1, ignored)) siteLatitudeDeg = ignored; return; }

  // Temma standby controls the RA motor: OFF = normal sidereal tracking,
  // ON = RA motor stopped. A GOTO is rejected with R5 while in standby.
  if (command.equalsIgnoreCase("STN-OFF")) {
    trackingEnabled = true;
    if (mountMode == MODE_IDLE || mountMode == MODE_STANDBY) mountMode = MODE_TRACKING;
    sendReply("stn-off");
    return;
  }
  if (command.equalsIgnoreCase("STN-ON")) {
    trackingEnabled = false;
    stopMotion();
    mountMode = MODE_STANDBY;
    sendReply("stn-on");
    return;
  }
  if (command.equalsIgnoreCase("STN-COD")) { sendReply(trackingEnabled ? "stn-off" : "stn-on"); return; }

  if (command == "v1") { highSpeed = false; sendReply("v1"); return; }
  if (command == "v2") { highSpeed = true; sendReply("v2"); return; }
  if (command.length() == 2 && command[0] == 'M') {
    const uint8_t bits = command[1];
    if ((bits & 0xE0) == 0x40 && (bits & 0x1E) != 0 &&
        (bits & 0x06) != 0x06 && (bits & 0x18) != 0x18) {
      setManualMotion(bits);
      return;
    }
  }
  if (command == "s") { sendReply((mountMode == MODE_SLEWING || mountMode == MODE_MANUAL) ? "1" : "0"); return; }

  if (command.startsWith("LA")) { raAxisRatePercent = command.substring(2).toInt(); return; }
  if (command.startsWith("LB")) { decAxisRatePercent = command.substring(2).toInt(); return; }
  if (command == "la") { sendReply(String("la ") + (raAxisRatePercent < 10 ? "0" : "") + String(raAxisRatePercent)); return; }
  if (command == "lb") { sendReply(String("lb ") + (decAxisRatePercent < 10 ? "0" : "") + String(decAxisRatePercent)); return; }
  if (command.startsWith("LM")) { int comma = command.indexOf(','); if (comma > 2) { lunarRARate = command.substring(2, comma).toInt(); lunarDecRate = command.substring(comma + 1).toInt(); } return; }
  if (command == "lm") { sendReply(String("lm  ") + lunarRARate + "," + lunarDecRate); return; }
  if (command == "g") { sendReply("g000000"); return; }
  if (command == "LL" || command == "LK") { sendReply("OK"); return; }

  // Unknown commands receive a distinct response only when explicitly queried.
  sendReply("?");
}

void setup() {
  Serial.begin(TEMMA_BAUD, SERIAL_8E1);
  inputLine.reserve(96);
}

void loop() {
  updateMotion();

  // A DTR-enabled USB open resets the Mega. The driver's first E request can
  // arrive during that reset, so supply a single valid E reply once the sketch
  // is running unless a normal command has already arrived.
  if (!startupHandshakeReplySent && !commandReceivedSinceBoot &&
      millis() >= STARTUP_HANDSHAKE_DELAY_MS) {
    sendCoordinates();
    startupHandshakeReplySent = true;
  }

  while (Serial.available()) {
    char character = (char)Serial.read();
    if (character == '\r') continue;
    if (character == '\n') {
      commandReceivedSinceBoot = true;
      handleCommand(inputLine);
      inputLine = "";
      continue;
    }
    if (inputLine.length() < 95) inputLine += character;
    else inputLine = "";
  }
}
