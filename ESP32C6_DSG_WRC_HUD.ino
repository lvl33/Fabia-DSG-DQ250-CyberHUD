#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// Piny interného displeja Waveshare ESP32-C6-LCD-1.47
#define LCD_MOSI 6
#define LCD_SCLK 7
#define LCD_CS   14
#define LCD_DC   15
#define LCD_RST  21
#define LCD_BL   22

// Pin pre relé spiatočkového svetla
#define REVERSE_RELAY_PIN 4

// Časovač prechodu do Demo režimu (30 sekúnd)
#define DEMO_TIMEOUT_MS 30000

// --- CYBERPUNK / RALLY NEÓNOVÁ PALETA (RGB565) ---
#define CP_BG        0x0821
#define CP_CYAN      0x07FF
#define CP_MAGENTA   0xF81F
#define CP_YELLOW    0xFFE0
#define CP_GREEN     0x07E8
#define CP_RED       0xF80A
#define CP_DARKCYAN  0x0333
#define CP_DARKMAG   0x4008
#define CP_OFFSEG    0x10A3
#define CP_WHITE     0xFFFF

// Fyzický displej + Canvas v 512 KB SRAM (Double Buffering = 0 % blikania)
Arduino_DataBus *bus = new Arduino_ESP32SPI(LCD_DC, LCD_CS, LCD_SCLK, LCD_MOSI);
Arduino_GFX *lcd = new Arduino_ST7789(bus, LCD_RST, 0, true, 172, 320, 34, 0, 34, 0);
Arduino_Canvas *gfx = new Arduino_Canvas(172, 320, lcd);

// BLE UUID pre Vgate iCar Pro BLE 4.0
static BLEUUID serviceUUID("0000fff0-0000-1000-8000-00805f9b34fb");
static BLEUUID charNotifyUUID("0000fff1-0000-1000-8000-00805f9b34fb");
static BLEUUID charWriteUUID("0000fff2-0000-1000-8000-00805f9b34fb");

bool doConnect = false;
bool connected = false;
bool demoMode  = false;

BLEAdvertisedDevice* myDevice = nullptr;
BLERemoteCharacteristic* pRemoteWrite  = nullptr;
BLERemoteCharacteristic* pRemoteNotify = nullptr;

String rxBuffer   = "";
String lastGear   = "";
String lastMode   = "";
String lastStatus = "";

unsigned long lastPollTime   = 0;
unsigned long scanStartTime  = 0;
unsigned long lastDemoSwitch = 0;
unsigned long lastBgScanTime = 0;
int demoIndex = 0;

struct DemoStep {
  const char* gear;
  const char* mode;
  uint16_t color;
  uint16_t delayMs;
};

DemoStep demoSequence[] = {
  {"P", "PARK",    CP_GREEN,   1200},
  {"R", "REVERSE", CP_RED,     1200},
  {"N", "NEUTRAL", CP_YELLOW,  1000},
  {"1", "DRIVE",   CP_CYAN,    800},
  {"2", "DRIVE",   CP_CYAN,    800},
  {"3", "DRIVE",   CP_CYAN,    800},
  {"4", "DRIVE",   CP_CYAN,    800},
  {"5", "DRIVE",   CP_CYAN,    800},
  {"6", "DRIVE",   CP_CYAN,    1200},
  {"5", "SPORT",   CP_MAGENTA, 700},
  {"4", "SPORT",   CP_MAGENTA, 700},
  {"3", "SPORT",   CP_MAGENTA, 1000},
  {"4", "MANUAL",  CP_YELLOW,  800},
  {"5", "MANUAL",  CP_YELLOW,  800}
};
const int totalDemoSteps = sizeof(demoSequence) / sizeof(demoSequence[0]);

void setReverseLight(bool active) {
  if (demoMode) {
    digitalWrite(REVERSE_RELAY_PIN, LOW);
    return;
  }
  digitalWrite(REVERSE_RELAY_PIN, active ? HIGH : LOW);
}

// --- RALLY 7-SEGMENTOVÉ POLYGÓNOVÉ BLOKY (45° SKOSENÉ HRANY) ---
void drawHSeg(int x, int y, int len, int thick, int slantShift, uint16_t col) {
  int half = thick / 2;
  for (int dy = -half; dy <= half; dy++) {
    int indent = abs(dy);
    int shift = (dy * slantShift) / thick;
    gfx->drawFastHLine(x + indent - shift, y + dy, len - 2 * indent, col);
  }
}

void drawVSeg(int xTop, int yTop, int len, int thick, int slantTotal, uint16_t col) {
  int half = thick / 2;
  for (int i = 0; i <= len; i++) {
    int indent = 0;
    if (i < half) indent = half - i;
    else if (i > len - half) indent = i - (len - half);
    int xCur = xTop - (i * slantTotal) / len;
    gfx->drawFastHLine(xCur - half + indent, yTop + i, thick - 2 * indent, col);
  }
}

void drawDiagBlock(int x0, int y0, int x1, int y1, int thick, uint16_t col) {
  int half = thick / 2;
  for (int dx = -half; dx <= half; dx++) {
    gfx->drawLine(x0 + dx, y0, x1 + dx, y1, col);
  }
}

void drawRallyGear(char c, int x, int y, int w, int h, uint16_t activeCol) {
  int t = 23;
  int gap = 4;
  int slant = 16;
  int halfH = h / 2;

  int xTop = x + slant;
  int xMid = x + slant / 2;
  int xBot = x;

  int yTop = y + t / 2;
  int yMid = y + halfH;
  int yBot = y + h - t / 2;

  bool a=0, b=0, cc=0, d=0, e=0, f=0, g=0, diagR=0, diagN=0;

  switch (c) {
    case '1': b = cc = true; break;
    case '2': a = b = g = e = d = true; break;
    case '3': a = b = g = cc = d = true; break;
    case '4': f = g = b = cc = true; break;
    case '5': a = f = g = cc = d = true; break;
    case '6': a = f = e = d = cc = g = true; break;
    case 'P': a = b = g = f = e = true; break;
    case 'R': a = b = g = f = e = diagR = true; break;
    case 'N': e = f = b = cc = diagN = true; break;
    default:  g = true; break;
  }

  drawHSeg(xTop + gap, yTop, w - 2 * gap, t, 3, a ? activeCol : CP_OFFSEG);
  drawHSeg(xMid + gap, yMid, w - 2 * gap, t, 3, g ? activeCol : CP_OFFSEG);
  drawHSeg(xBot + gap, yBot, w - 2 * gap, t, 3, d ? activeCol : CP_OFFSEG);

  drawVSeg(xTop + t/2,     yTop + gap, halfH - t/2 - 2*gap, t, slant/2, f  ? activeCol : CP_OFFSEG);
  drawVSeg(xTop + w - t/2, yTop + gap, halfH - t/2 - 2*gap, t, slant/2, b  ? activeCol : CP_OFFSEG);
  drawVSeg(xMid + t/2,     yMid + gap, halfH - t/2 - 2*gap, t, slant/2, e  ? activeCol : CP_OFFSEG);
  drawVSeg(xMid + w - t/2, yMid + gap, halfH - t/2 - 2*gap, t, slant/2, cc ? activeCol : CP_OFFSEG);

  if (diagR) drawDiagBlock(xMid + w/2 - 4, yMid + 8, xBot + w - t/2 - 2, yBot - 2, t - 2, activeCol);
  if (diagN) drawDiagBlock(xTop + t/2 + 4, yTop + 6, xBot + w - t/2 - 4, yBot - 6, t - 4, activeCol);
}

void drawCyberFrame(uint16_t accentColor, const char* headerText) {
  gfx->fillScreen(CP_BG);

  gfx->drawLine(18, 6, 154, 6, accentColor);
  gfx->drawLine(154, 6, 166, 18, accentColor);
  gfx->drawLine(166, 18, 166, 302, accentColor);
  gfx->drawLine(166, 302, 154, 314, accentColor);
  gfx->drawLine(154, 314, 18, 314, accentColor);
  gfx->drawLine(18, 314, 6, 302, accentColor);
  gfx->drawLine(6, 302, 6, 18, accentColor);
  gfx->drawLine(6, 18, 18, 6, accentColor);

  gfx->drawRect(10, 12, 152, 296, CP_DARKMAG);

  gfx->fillRect(14, 16, 144, 22, CP_DARKCYAN);
  gfx->setTextSize(1);
  gfx->setTextColor(CP_CYAN);
  gfx->setCursor(20, 23);
  gfx->print(headerText);

  gfx->fillRect(16, 258, 35, 4, CP_MAGENTA);
  gfx->fillRect(55, 258, 15, 4, CP_CYAN);
  gfx->fillRect(121, 258, 35, 4, CP_MAGENTA);
}

void showBleStatus(const char* title, const char* line1, const char* line2, uint16_t statusColor) {
  drawCyberFrame(statusColor, "SYS//DQ250.CAN");

  gfx->drawLine(86, 60, 114, 88, statusColor);
  gfx->drawLine(114, 88, 86, 116, statusColor);
  gfx->drawLine(86, 116, 58, 88, statusColor);
  gfx->drawLine(58, 88, 86, 60, statusColor);
  gfx->fillCircle(86, 88, 7, CP_MAGENTA);

  gfx->setTextSize(2);
  gfx->setTextColor(statusColor);
  int tX = (172 - ((int)strlen(title) * 12)) / 2;
  gfx->setCursor(max(10, tX), 135);
  gfx->print(title);

  gfx->setTextSize(1);
  gfx->setTextColor(CP_WHITE);
  int l1X = (172 - ((int)strlen(line1) * 6)) / 2;
  gfx->setCursor(max(12, l1X), 168);
  gfx->print(line1);

  gfx->setTextColor(CP_CYAN);
  int l2X = (172 - ((int)strlen(line2) * 6)) / 2;
  gfx->setCursor(max(12, l2X), 188);
  gfx->print(line2);

  // Stály informačný riadok o pine spiatočkového relé pred spustením dema
  gfx->fillRect(18, 212, 136, 18, CP_DARKMAG);
  gfx->setTextColor(CP_YELLOW);
  gfx->setCursor(27, 217);
  gfx->print("SPIATOCKA: GPIO 4");

  gfx->setTextSize(2);
  gfx->setTextColor(CP_MAGENTA);
  gfx->setCursor(20, 278);
  gfx->print("NET:OFFLINE");

  gfx->flush();
}

void drawGaugeFrame(bool isDemo) {
  lastStatus = "";
  if (isDemo) {
    drawCyberFrame(CP_MAGENTA, "DEMO//SIM.MODE");
    gfx->fillCircle(148, 27, 4, CP_YELLOW);
  } else {
    drawCyberFrame(CP_CYAN, "SYS//DQ250.CAN");
    gfx->fillCircle(148, 27, 4, CP_GREEN);
  }
  gfx->flush();
}

void updateGearUI(String gear, String mode, uint16_t mainColor) {
  if (gear == lastGear && mode == lastMode) return;
  lastGear = gear;
  lastMode = mode;

  gfx->fillRect(14, 42, 144, 212, CP_BG);

  char gChar = gear.length() > 0 ? gear.charAt(0) : '-';
  drawRallyGear(gChar, 20, 50, 114, 192, mainColor);

  gfx->fillRect(14, 266, 144, 38, CP_BG);
  gfx->setTextSize(2);
  gfx->setTextColor(CP_YELLOW);
  int modeX = (172 - ((int)mode.length() * 12)) / 2;
  gfx->setCursor(max(12, modeX), 278);
  gfx->print(mode);

  gfx->flush();
}
// Dekódovanie priamej CAN správy 0x540 z DQ250 (HW: AD / PQ35) cez Vgate ATMA
void parseVgateCanLine(String line) {
  line.trim();
  line.replace(" ", "");

  if (!line.startsWith("540") || line.length() < 11) return;

  uint8_t b1 = (uint8_t)strtol(line.substring(5, 7).c_str(), NULL, 16);
  uint8_t b3 = (uint8_t)strtol(line.substring(9, 11).c_str(), NULL, 16);

  uint8_t gearNib = b3 & 0x0F;        // Reálne zaradený stupeň (1-6, 7=R, 8=P, 9=N)
  uint8_t modeNib = (b1 >> 4) & 0x0F; // Režim páky (5=D, 6=S, 7=M)

  setReverseLight(gearNib == 7); // Relé spiatočky na GPIO 4 pri zaradenom R

  String modeText = "DRIVE";
  uint16_t modeColor = CP_CYAN;

  if (modeNib == 0x06)      { modeText = "SPORT";  modeColor = CP_MAGENTA; }
  else if (modeNib == 0x07) { modeText = "MANUAL"; modeColor = CP_YELLOW;  }

  switch (gearNib) {
    case 1: case 2: case 3: case 4: case 5: case 6:
      updateGearUI(String(gearNib), modeText, modeColor);
      break;
    case 7: updateGearUI("R", "REVERSE", CP_RED);    break;
    case 8: updateGearUI("P", "PARK",    CP_GREEN);  break;
    case 9: updateGearUI("N", "NEUTRAL", CP_YELLOW); break;
    default: break;
  }
}

static void notifyCallback(BLERemoteCharacteristic* pBLERemoteCharacteristic, uint8_t* pData, size_t length, bool isNotify) {
  for (size_t i = 0; i < length; i++) {
    char c = (char)pData[i];
    if (c == '\r' || c == '\n' || c == '>') {
      if (rxBuffer.length() > 0) {
        parseVgateCanLine(rxBuffer);
        rxBuffer = "";
      }
    } else {
      rxBuffer += c;
    }
  }
}

void sendObdCommand(String cmd) {
  if (connected && pRemoteWrite != nullptr) {
    cmd += "\r";
    pRemoteWrite->writeValue((uint8_t*)cmd.c_str(), cmd.length(), false);
  }
}

class MyClientCallback : public BLEClientCallbacks {
  void onConnect(BLEClient* pclient) {}
  void onDisconnect(BLEClient* pclient) {
    connected = false;
    demoMode  = false;
    lastGear  = "";
    lastMode  = "";
    scanStartTime = millis();
    setReverseLight(false);
    showBleStatus("LINK LOST", "Vgate odpojeny", "Restartujem scan...", CP_RED);
  }
};

class MyAdvertisedDeviceCallbacks: public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertisedDevice) {
    String devName = advertisedDevice.getName().c_str();
    if ((advertisedDevice.haveServiceUUID() && advertisedDevice.isAdvertisingService(serviceUUID)) ||
        devName.indexOf("Vgate") != -1 || devName.indexOf("iCar") != -1 || 
        devName.indexOf("V-LINK") != -1 || devName.indexOf("OBD") != -1) {
      BLEDevice::getScan()->stop();
      myDevice = new BLEAdvertisedDevice(advertisedDevice);
      doConnect = true;
    }
  }
};

bool connectToOBD() {
  String devName = myDevice->getName().c_str();
  if (devName == "") devName = myDevice->getAddress().toString().c_str();

  showBleStatus("LINKING", devName.c_str(), "Overujem Vgate...", CP_YELLOW);

  BLEClient* pClient = BLEDevice::createClient();
  pClient->setClientCallbacks(new MyClientCallback());

  if (!pClient->connect(myDevice)) {
    showBleStatus("ERR // BT", "Pripojenie zlyhalo", "Opakujem...", CP_RED);
    return false;
  }

  BLERemoteService* pRemoteService = pClient->getService(serviceUUID);
  if (pRemoteService == nullptr) {
    showBleStatus("ERR // UUID", "Chyba sluzba FFF0", "Odpojene", CP_RED);
    pClient->disconnect();
    return false;
  }

  pRemoteNotify = pRemoteService->getCharacteristic(charNotifyUUID);
  pRemoteWrite  = pRemoteService->getCharacteristic(charWriteUUID);

  if (pRemoteNotify == nullptr || pRemoteWrite == nullptr) {
    showBleStatus("ERR // CH", "Chyba RX/TX kanal", "Odpojene", CP_RED);
    pClient->disconnect();
    return false;
  }

  if (pRemoteNotify->canNotify()) {
    pRemoteNotify->registerForNotify(notifyCallback);
  }

  connected = true;
  demoMode  = false;
  lastGear  = "";
  lastMode  = "";

  showBleStatus("ONLINE", devName.c_str(), "Nastavujem CAN 540...", CP_GREEN);
  delay(400);

  sendObdCommand("ATZ");      delay(600);
  sendObdCommand("ATE0");     delay(150);
  sendObdCommand("ATL0");     delay(150);
  sendObdCommand("ATS0");     delay(150);
  sendObdCommand("ATH1");     delay(150);
  sendObdCommand("ATSP6");    delay(150);
  sendObdCommand("ATCAF0");   delay(150);
  sendObdCommand("ATCF540");  delay(150);
  sendObdCommand("ATCM7FF");  delay(150);

  drawGaugeFrame(false);
  updateGearUI("-", "LISTEN", CP_CYAN);

  sendObdCommand("ATMA");
  return true;
}

void setup() {
  Serial.begin(115200);
  pinMode(REVERSE_RELAY_PIN, OUTPUT);
  setReverseLight(false);

  ledcAttach(LCD_BL, 5000, 8);
  ledcWrite(LCD_BL, 128);

  gfx->begin();
  showBleStatus("BOOTING", "CyberHUD v1.6", "Rele spiatocky: PIN 4", CP_CYAN);
  delay(1500);

  BLEDevice::init("CYBER-DSG");
  BLEScan* pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setInterval(1349);
  pBLEScan->setWindow(449);
  pBLEScan->setActiveScan(true);

  scanStartTime = millis();
}

void loop() {
  if (doConnect) {
    connectToOBD();
    doConnect = false;
  }

  // 1. Režim hľadania Vgate adaptéra (30s do Demo režimu)
  if (!connected && !demoMode) {
    unsigned long elapsed = millis() - scanStartTime;
    if (elapsed >= DEMO_TIMEOUT_MS) {
      demoMode = true;
      lastGear = "";
      lastMode = "";
      demoIndex = 0;
      setReverseLight(false);

      drawGaugeFrame(true);
      updateGearUI(demoSequence[0].gear, demoSequence[0].mode, demoSequence[0].color);
      lastDemoSwitch = millis();
      lastBgScanTime = millis();
      return;
    }

    int secLeft = (DEMO_TIMEOUT_MS - elapsed) / 1000 + 1;
    char countdownStr[32];
    snprintf(countdownStr, sizeof(countdownStr), "Demo rezim za: %ds", secLeft);

    showBleStatus("SCANNING", "Hladam Vgate BLE...", countdownStr, CP_CYAN);
    BLEDevice::getScan()->start(2, false);
    return;
  }

  // 2. Demo režim (simulácia radenia + tichý scan na pozadí každých 10s)
  if (demoMode && !connected) {
    if (millis() - lastDemoSwitch >= demoSequence[demoIndex].delayMs) {
      lastDemoSwitch = millis();
      demoIndex = (demoIndex + 1) % totalDemoSteps;
      updateGearUI(demoSequence[demoIndex].gear, demoSequence[demoIndex].mode, demoSequence[demoIndex].color);
    }

    if (millis() - lastBgScanTime > 10000) {
      lastBgScanTime = millis();
      BLEDevice::getScan()->start(1, false);
    }
    return;
  }

  // 3. Ochrana proti zaplneniu buffera Vgate pri odposluchu ATMA
  if (connected && (millis() - lastPollTime > 5000)) {
    lastPollTime = millis();
    if (rxBuffer.indexOf("BUFFERFULL") != -1 || rxBuffer.indexOf("STOPPED") != -1) {
      rxBuffer = "";
      sendObdCommand("ATMA");
    }
  }
}
