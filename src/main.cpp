/*
- ESP32 IoT RFID Smart Parking System (4-Slot) - Flash-Optimized Native SMTPS
- Features:
-  - Strict IR + RFID Entry/Exit State Machine (15s timeout)
-  - Dynamic First-Scan Card-to-Member Pairing (4 Members)
-  - Smooth 3-degree Servo Barrier Sweep (Entry: 3s, Exit: 2s)
-  - 16x2 I2C LCD (0x27) with Continuous Marquee + 4 Green / 4 Red Slot LEDs
-  - NTP IST Time Sync + Lightweight Native Gmail SMTP HTML Receipts (Port 465)
-  - Serial Commands: STATUS, MEMBERS, IN, OUT, RESET, RESETCARDS
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include <time.h>

// ===================== USER CONFIGURATION =====================
const char* WIFI_SSID           = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD       = "YOUR_WIFI_PASSWORD";

const char* SENDER_EMAIL        = "YOUR_GMAIL_ADDRESS";
const char* SENDER_APP_PASSWORD = "YOUR_16_CHAR_APP_PASSWORD";
const char* SMTP_HOST           = "smtp.gmail.com";
const int   SMTP_PORT           = 465;

const int   TOTAL_SLOTS         = 4;
const float RATE_PER_MIN_INR    = 10.0f;                      // Billing rate (Rs. 10/min, min Rs. 20)
const float MIN_FEE_INR         = 20.0f;

// Marquee settings (trailing spaces create a clean gap before text repeats)
const char* MARQUEE_TEXT        = "Automated parking system    ";
const unsigned long MARQUEE_SPEED_MS = 350;                   // Lower = faster scroll

// ===================== PIN DEFINITIONS =====================
// MFRC522 (VSPI: SCK=18, MISO=19, MOSI=23)
#define RFID_SS_PIN       5
#define RFID_RST_PIN      4

// IR Sensors (Active-LOW, input-only pins)
#define ENTRY_IR_PIN      34
#define EXIT_IR_PIN       35

// Servo Motors
#define ENTRY_SERVO_PIN   14
#define EXIT_SERVO_PIN    13

// Slot Status LEDs (4 Green = Free, 4 Red = Occupied)
const uint8_t GREEN_LED_PINS[TOTAL_SLOTS] = {16, 17, 25, 26};
const uint8_t RED_LED_PINS[TOTAL_SLOTS]   = {27, 32, 33, 2};

// ===================== TIMING CONSTANTS =====================
const unsigned long ID_WAIT_TIMEOUT_MS   = 15000;
const unsigned long IDLE_TOGGLE_MS       = 3000;
const unsigned long IR_DEBOUNCE_MS       = 250;
const unsigned long ENTRY_GATE_HOLD_MS   = 3000;
const unsigned long EXIT_GATE_HOLD_MS    = 2000;
const int           SERVO_CLOSED_ANGLE   = 0;
const int           SERVO_OPEN_ANGLE     = 90;

// ===================== HARDWARE OBJECTS =====================
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
LiquidCrystal_I2C lcd(0x27, 16, 2);
Servo entryServo;
Servo exitServo;

// ===================== DATA STRUCTURES =====================
struct Member {
  const char* name;
  const char* email;
  String uid;          // Dynamically paired on first scan
  bool parked;
  int slotIndex;       // 0..3 or -1
  time_t entryTime;
};

Member members[TOTAL_SLOTS] = {
  {"Vinayak SB", "vinayakbiradar6361@gmail.com", "", false, -1, 0},
  {"Gururaj",    "honwadgururaj@gmail.com",      "", false, -1, 0},
  {"Raghu",      "therocks3416@gmail.com",       "", false, -1, 0},
  {"Kishor",     "kishoream25@gmail.com",        "", false, -1, 0}
};

bool slotOccupied[TOTAL_SLOTS] = {false, false, false, false};

enum SystemState {
  STATE_IDLE,
  STATE_WAIT_ENTRY_ID,
  STATE_WAIT_EXIT_ID
};

SystemState currentState       = STATE_IDLE;
unsigned long stateStartMs     = 0;
unsigned long lastIdleToggleMs = 0;
unsigned long lastMarqueeMs    = 0;
unsigned long lastEntryIrMs    = 0;
unsigned long lastExitIrMs     = 0;
bool showSlotCounts            = true;
size_t marqueeIndex            = 0;
int entryServoPos              = SERVO_CLOSED_ANGLE;
int exitServoPos               = SERVO_CLOSED_ANGLE;

// ===================== LOGGING & LCD HELPERS =====================
void logMsg(const char* tag, const String& msg) {
  Serial.printf("[%7lu ms] [%-7s] %s\n", millis(), tag, msg.c_str());
}

void lcdPrint(const String& line1, const String& line2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(line2.substring(0, 16));
  logMsg("LCD", "'" + line1 + "' / '" + line2 + "'");
}

int getOccupiedCount() {
  int count = 0;
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    if (slotOccupied[i]) count++;
  }
  return count;
}

int findFirstFreeSlot() {
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    if (!slotOccupied[i]) return i;
  }
  return -1;
}

void updateSlotLEDs() {
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    digitalWrite(GREEN_LED_PINS[i], slotOccupied[i] ? LOW : HIGH);
    digitalWrite(RED_LED_PINS[i],   slotOccupied[i] ? HIGH : LOW);
  }
}

void updateMarqueeRow() {
  size_t len = strlen(MARQUEE_TEXT);
  char row0[17];
  for (int i = 0; i < 16; i++) {
    row0[i] = MARQUEE_TEXT[(marqueeIndex + i) % len];
  }
  row0[16] = '\0';
  lcd.setCursor(0, 0);
  lcd.print(row0);
  marqueeIndex = (marqueeIndex + 1) % len;
}

void updateIdleBottomRow() {
  char row1[17];
  if (showSlotCounts) {
    int occ = getOccupiedCount();
    int freeSlots = TOTAL_SLOTS - occ;
    snprintf(row1, sizeof(row1), "Free:%d Occ:%d/4  ", freeSlots, occ);
  } else {
    snprintf(row1, sizeof(row1), "1:%c 2:%c 3:%c 4:%c ",
             slotOccupied[0] ? 'O' : 'F',
             slotOccupied[1] ? 'O' : 'F',
             slotOccupied[2] ? 'O' : 'F',
             slotOccupied[3] ? 'O' : 'F');
  }
  lcd.setCursor(0, 1);
  lcd.print(row1);
}

void showIdleLCD() {
  lcd.clear();
  updateMarqueeRow();
  updateIdleBottomRow();
  lastMarqueeMs = millis();
}

// ===================== SMOOTH SERVO CONTROL =====================
void sweepServo(Servo& srv, int& currentPos, int targetAngle) {
  int step = (targetAngle > currentPos) ? 3 : -3;
  while (currentPos != targetAngle) {
    currentPos += step;
    if ((step > 0 && currentPos > targetAngle) || (step < 0 && currentPos < targetAngle)) {
      currentPos = targetAngle;
    }
    srv.write(currentPos);
    delay(15);
  }
}

void operateGate(Servo& srv, int& currentPos, unsigned long holdMs, const char* gateName) {
  logMsg("SERVO", String(gateName) + " opening to 90 deg");
  sweepServo(srv, currentPos, SERVO_OPEN_ANGLE);
  delay(holdMs);
  logMsg("SERVO", String(gateName) + " closing to 0 deg");
  sweepServo(srv, currentPos, SERVO_CLOSED_ANGLE);
}

// ===================== TIME & WIFI HELPERS =====================
String formatIST(time_t t) {
  if (t < 100000) return "Time N/A";
  struct tm tmInfo;
  localtime_r(&t, &tmInfo);
  char buf[32];
  strftime(buf, sizeof(buf), "%d-%b-%Y %I:%M:%S %p IST", &tmInfo);
  return String(buf);
}

void connectWiFiAndNTP() {
  lcdPrint("Connecting WiFi", "Please Wait...");
  logMsg("WIFI", "Connecting to SSID '" + String(WIFI_SSID) + "'...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(300);
  }

  if (WiFi.status() == WL_CONNECTED) {
    logMsg("WIFI", "Connected! IP: " + WiFi.localIP().toString());
    configTime(19800, 0, "pool.ntp.org", "time.nist.gov"); // IST = UTC+5:30
    lcdPrint("WiFi Connected", WiFi.localIP().toString());
    delay(1200);
  } else {
    logMsg("WIFI", "WiFi failed - running in offline mode");
    lcdPrint("WiFi Failed!", "Offline Mode");
    delay(1500);
  }
}

// ===================== LIGHTWEIGHT NATIVE GMAIL SMTP =====================
String base64Encode(const char* input) {
  static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t len = strlen(input);
  String out;
  out.reserve(((len + 2) / 3) * 4);

  for (size_t i = 0; i < len; i += 3) {
    uint32_t a = (uint8_t)input[i];
    uint32_t b = (i + 1 < len) ? (uint8_t)input[i + 1] : 0;
    uint32_t c = (i + 2 < len) ? (uint8_t)input[i + 2] : 0;
    uint32_t triple = (a << 16) | (b << 8) | c;

    out += table[(triple >> 18) & 0x3F];
    out += table[(triple >> 12) & 0x3F];
    out += (i + 1 < len) ? table[(triple >> 6) & 0x3F] : '=';
    out += (i + 2 < len) ? table[triple & 0x3F]        : '=';
  }
  return out;
}

bool waitSmtpCode(WiFiClientSecure& client, int expectedCode, unsigned long timeoutMs = 8000) {
  unsigned long start = millis();
  String line = "";

  while (millis() - start < timeoutMs) {
    while (client.available()) {
      char c = client.read();
      if (c == '\r') continue;
      if (c == '\n') {
        if (line.length() >= 3 && isDigit(line[0]) && isDigit(line[1]) && isDigit(line[2])) {
          int code = line.substring(0, 3).toInt();
          if (line.length() == 3 || line[3] == ' ') {
            if (code == expectedCode) return true;
            logMsg("SMTP", "Unexpected reply: " + line);
            return false;
          }
        }
        line = "";
      } else if (line.length() < 160) {
        line += c;
      }
    }
    if (!client.connected() && !client.available()) break;
    delay(5);
  }
  logMsg("SMTP", "Timeout waiting for " + String(expectedCode));
  return false;
}

bool sendParkingEmail(const Member& m, bool isEntry, time_t exitTime = 0, float fee = 0.0f) {
  if (WiFi.status() != WL_CONNECTED) {
    logMsg("SMTP", "Skipped - WiFi offline");
    return false;
  }

  lcdPrint("Sending Email...", m.name);

  WiFiClientSecure client;
  client.setInsecure();

  if (!client.connect(SMTP_HOST, SMTP_PORT)) {
    logMsg("SMTP", "TLS connect failed");
    return false;
  }

  if (!waitSmtpCode(client, 220)) { client.stop(); return false; }

  client.print("EHLO esp32.local\r\n");
  if (!waitSmtpCode(client, 250)) { client.stop(); return false; }

  client.print("AUTH LOGIN\r\n");
  if (!waitSmtpCode(client, 334)) { client.stop(); return false; }

  client.print(base64Encode(SENDER_EMAIL) + "\r\n");
  if (!waitSmtpCode(client, 334)) { client.stop(); return false; }

  client.print(base64Encode(SENDER_APP_PASSWORD) + "\r\n");
  if (!waitSmtpCode(client, 235)) { client.stop(); return false; }

  client.printf("MAIL FROM:<%s>\r\n", SENDER_EMAIL);
  if (!waitSmtpCode(client, 250)) { client.stop(); return false; }

  client.printf("RCPT TO:<%s>\r\n", m.email);
  if (!waitSmtpCode(client, 250)) { client.stop(); return false; }

  client.print("DATA\r\n");
  if (!waitSmtpCode(client, 354)) { client.stop(); return false; }

  char subject[80];
  char html[640];
  String entryStr = formatIST(m.entryTime);

  if (isEntry) {
    snprintf(subject, sizeof(subject), "Parking Entry Confirmation - Slot %d", m.slotIndex + 1);
    snprintf(html, sizeof(html),
             "<h3>Smart Parking Entry Receipt</h3>"
             "<p><b>Member:</b> %s</p>"
             "<p><b>Card UID:</b> %s</p>"
             "<p><b>Assigned Slot:</b> Slot %d</p>"
             "<p><b>Entry Time:</b> %s</p>"
             "<p>Thank you for parking with us.</p>",
             m.name, m.uid.c_str(), m.slotIndex + 1, entryStr.c_str());
  } else {
    long durationSec = (exitTime > m.entryTime) ? (long)(exitTime - m.entryTime) : 0;
    long mins = durationSec / 60;
    long secs = durationSec % 60;
    String exitStr = formatIST(exitTime);

    snprintf(subject, sizeof(subject), "Parking Exit Invoice - Rs. %.2f", fee);
    snprintf(html, sizeof(html),
             "<h3>Smart Parking Exit Invoice</h3>"
             "<p><b>Member:</b> %s</p>"
             "<p><b>Card UID:</b> %s</p>"
             "<p><b>Slot Freed:</b> Slot %d</p>"
             "<p><b>Entry Time:</b> %s</p>"
             "<p><b>Exit Time:</b> %s</p>"
             "<p><b>Duration:</b> %ld min %ld sec</p>"
             "<p><b>Total Fee:</b> Rs. %.2f</p>",
             m.name, m.uid.c_str(), m.slotIndex + 1,
             entryStr.c_str(), exitStr.c_str(), mins, secs, fee);
  }

  client.printf("From: Automated Parking System <%s>\r\n", SENDER_EMAIL);
  client.printf("To: %s <%s>\r\n", m.name, m.email);
  client.printf("Subject: %s\r\n", subject);
  client.print("MIME-Version: 1.0\r\n");
  client.print("Content-Type: text/html; charset=utf-8\r\n");
  client.print("Content-Transfer-Encoding: 7bit\r\n\r\n");
  client.print(html);
  client.print("\r\n.\r\n");

  if (!waitSmtpCode(client, 250, 10000)) { client.stop(); return false; }

  client.print("QUIT\r\n");
  client.stop();
  logMsg("SMTP", "Email sent successfully to " + String(m.email));
  return true;
}

// ===================== RFID & MEMBER LOGIC =====================
String readRFIDCard() {
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) {
    return "";
  }
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return uid;
}

int findOrPairMember(const String& uid) {
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    if (members[i].uid == uid) return i;
  }
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    if (members[i].uid.length() == 0) {
      members[i].uid = uid;
      logMsg("RFID", "Paired new UID " + uid + " -> " + String(members[i].name));
      return i;
    }
  }
  return -1; // All 4 member slots already paired to other cards
}

void handleEntryScan(const String& uid) {
  int idx = findOrPairMember(uid);
  if (idx < 0) {
    lcdPrint("Unregistered ID", "Access Denied");
    delay(1500);
    return;
  }
  if (members[idx].parked) {
    lcdPrint("Already Parked!", "Slot " + String(members[idx].slotIndex + 1));
    delay(1500);
    return;
  }

  int freeSlot = findFirstFreeSlot();
  if (freeSlot < 0) {
    lcdPrint("PARKING FULL!", "Entry Denied");
    delay(1500);
    return;
  }

  slotOccupied[freeSlot] = true;
  members[idx].parked    = true;
  members[idx].slotIndex = freeSlot;
  members[idx].entryTime = time(nullptr);
  updateSlotLEDs();

  lcdPrint("Welcome " + String(members[idx].name), "Go to Slot " + String(freeSlot + 1));
  operateGate(entryServo, entryServoPos, ENTRY_GATE_HOLD_MS, "Entry Gate");
  sendParkingEmail(members[idx], true);
}

void handleExitScan(const String& uid) {
  int idx = -1;
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    if (members[i].uid == uid) {
      idx = i;
      break;
    }
  }

  if (idx < 0 || !members[idx].parked) {
    lcdPrint("Not Parked!", "Exit Denied");
    delay(1500);
    return;
  }

  time_t exitTime = time(nullptr);
  long durationSec = (exitTime > members[idx].entryTime) ? (long)(exitTime - members[idx].entryTime) : 0;
  float mins = ceil(durationSec / 60.0f);
  float fee  = max(MIN_FEE_INR, mins * RATE_PER_MIN_INR);

  int freedSlot = members[idx].slotIndex;
  Member snapshot = members[idx];

  slotOccupied[freedSlot] = false;
  members[idx].parked     = false;
  members[idx].slotIndex  = -1;
  updateSlotLEDs();

  lcdPrint("Goodbye!", "Fee: Rs " + String(fee, 0));
  operateGate(exitServo, exitServoPos, EXIT_GATE_HOLD_MS, "Exit Gate");
  sendParkingEmail(snapshot, false, exitTime, fee);
}

// ===================== SERIAL COMMANDS =====================
void handleSerialCommands() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  cmd.toUpperCase();

  if (cmd == "STATUS") {
    logMsg("STATUS", "Occupied: " + String(getOccupiedCount()) + "/4 | Free Heap: " + String(ESP.getFreeHeap()));
  } else if (cmd == "MEMBERS") {
    for (int i = 0; i < TOTAL_SLOTS; i++) {
      logMsg("MEMBER", String(members[i].name) + " | UID: " +
             (members[i].uid.length() ? members[i].uid : "Unpaired") +
             " | Parked: " + (members[i].parked ? "Slot " + String(members[i].slotIndex + 1) : "No"));
    }
  } else if (cmd == "IN") {
    currentState = STATE_WAIT_ENTRY_ID;
    stateStartMs = millis();
    lcdPrint("Show your ID", "card for entry");
  } else if (cmd == "OUT") {
    currentState = STATE_WAIT_EXIT_ID;
    stateStartMs = millis();
    lcdPrint("Show your ID", "card for exit");
  } else if (cmd == "RESET") {
    for (int i = 0; i < TOTAL_SLOTS; i++) {
      slotOccupied[i] = false;
      members[i].parked = false;
      members[i].slotIndex = -1;
    }
    updateSlotLEDs();
    currentState = STATE_IDLE;
    showIdleLCD();
    logMsg("RESET", "All slots cleared");
  } else if (cmd == "RESETCARDS") {
    for (int i = 0; i < TOTAL_SLOTS; i++) members[i].uid = "";
    logMsg("RESET", "All paired RFID cards cleared");
  }
}

// ===================== SETUP & LOOP =====================
void setup() {
  Serial.begin(115200);
  delay(200);
  logMsg("BOOT", "ESP32 Smart Parking System Starting...");

  // IR Sensors
  pinMode(ENTRY_IR_PIN, INPUT);
  pinMode(EXIT_IR_PIN, INPUT);

  // Slot LEDs
  for (int i = 0; i < TOTAL_SLOTS; i++) {
    pinMode(GREEN_LED_PINS[i], OUTPUT);
    pinMode(RED_LED_PINS[i], OUTPUT);
  }
  updateSlotLEDs();

  // I2C LCD
  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();

  // RFID SPI
  SPI.begin(18, 19, 23, RFID_SS_PIN);
  rfid.PCD_Init();
  logMsg("RFID", "MFRC522 initialized");

  // Servos on dedicated ESP32 hardware timers
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  entryServo.setPeriodHertz(50);
  exitServo.setPeriodHertz(50);
  entryServo.attach(ENTRY_SERVO_PIN, 500, 2400);
  exitServo.attach(EXIT_SERVO_PIN, 500, 2400);
  entryServo.write(SERVO_CLOSED_ANGLE);
  exitServo.write(SERVO_CLOSED_ANGLE);

  // Wi-Fi & NTP
  connectWiFiAndNTP();

  lastIdleToggleMs = millis();
  showIdleLCD();
}

void loop() {
  handleSerialCommands();
  unsigned long now = millis();

  if (currentState == STATE_IDLE) {
    // Continuous marquee scroll on Row 0 (non-blocking, no screen flicker)
    if (now - lastMarqueeMs >= MARQUEE_SPEED_MS) {
      lastMarqueeMs = now;
      updateMarqueeRow();
    }

    // Alternate slot summary on Row 1 every 3 seconds
    if (now - lastIdleToggleMs >= IDLE_TOGGLE_MS) {
      lastIdleToggleMs = now;
      showSlotCounts = !showSlotCounts;
      updateIdleBottomRow();
    }

    // Check Entry IR (Active-LOW)
    if (digitalRead(ENTRY_IR_PIN) == LOW && (now - lastEntryIrMs > IR_DEBOUNCE_MS)) {
      lastEntryIrMs = now;
      if (getOccupiedCount() >= TOTAL_SLOTS) {
        lcdPrint("PARKING FULL!", "Entry Denied");
        delay(1500);
        showIdleLCD();
      } else {
        currentState = STATE_WAIT_ENTRY_ID;
        stateStartMs = now;
        lcdPrint("Show your ID", "card for entry");
      }
    }
    // Check Exit IR (Active-LOW)
    else if (digitalRead(EXIT_IR_PIN) == LOW && (now - lastExitIrMs > IR_DEBOUNCE_MS)) {
      lastExitIrMs = now;
      if (getOccupiedCount() == 0) {
        lcdPrint("LOT IS EMPTY!", "No Vehicle In");
        delay(1500);
        showIdleLCD();
      } else {
        currentState = STATE_WAIT_EXIT_ID;
        stateStartMs = now;
        lcdPrint("Show your ID", "card for exit");
      }
    }
  } else {
    // Waiting for RFID scan (Entry or Exit)
    if (now - stateStartMs >= ID_WAIT_TIMEOUT_MS) {
      logMsg("STATE", "ID wait timed out - returning to IDLE");
      currentState = STATE_IDLE;
      showIdleLCD();
      return;
    }

    String uid = readRFIDCard();
    if (uid.length() > 0) {
      logMsg("RFID", "Scanned UID: " + uid);
      if (currentState == STATE_WAIT_ENTRY_ID) {
        handleEntryScan(uid);
      } else if (currentState == STATE_WAIT_EXIT_ID) {
        handleExitScan(uid);
      }
      currentState = STATE_IDLE;
      lastIdleToggleMs = millis();
      showIdleLCD();
    }
  }
}