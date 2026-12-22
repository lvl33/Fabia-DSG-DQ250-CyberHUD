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
uint16_t lastBorderCol = 0;

unsigned long lastPollTime   = 0;
unsigned long scanStartTime  = 0;
unsigned long lastDemoTick   = 0;
unsigned long lastBgScanTime = 0;

// Simulácia otáčok a radenia v Demo režime
int demoPhase = 0;
int demoGear  = 1;
int demoRpm   = 900;
unsigned long phaseTimer = 0;

void setReverseLight(bool active) {
  if (demoMode) {
    digitalWrite(REVERSE_RELAY_PIN, LOW);
    return;
  }
  digitalWrite(REVERSE_RELAY_PIN, active ? HIGH : LOW);
}

uint16_t getRpmBorderColor(int rpm) {
  if (rpm < 4000) return CP_GREEN;
  if (rpm < 6000) return CP_YELLOW;
  return CP_RED;
}

// --- PRESNÁ GEOMETRIA RALLY SEGMENTOV S ROVNAKOU MEDZEROU V KAŽDOM ROXU ---
// Globálny sklon znaku podľa aktuálnej Y súradnice (zaručí rovnobežné 45° škáry)
int getSlantOffset(int yCur, int yTop, int totalH, int totalSlant) {
  return totalSlant - ((yCur - yTop) * totalSlant) / totalH;
}

// Vodorovný segment (A, G, D) vykreslený v jednotnej zošikmenej súradnicovej sústave
void drawHSegUniform(int xRectLeft, int yCenter, int len, int thick, int yTop, int totalH, int totalSlant, uint16_t col) {
  int halfT = thick / 2;
  for (int dy = -halfT; dy <= halfT; dy++) {
    int yCur = yCenter + dy;
    int indent = abs(dy); // Presné 45° skosenie špičiek
    int sl = getSlantOffset(yCur, yTop, totalH, totalSlant);
    int wCur = len - 2 * indent;
    if (wCur > 0) {
      gfx->drawFastHLine(xRectLeft + indent + sl, yCur, wCur, col);
    }
  }
}

// Zvislý segment (F, B, E, C) vykreslený v rovnakej zošikmenej sústave
void drawVSegUniform(int xRectCenter, int yTopSeg, int len, int thick, int yTop, int totalH, int totalSlant, uint16_t col) {
  int halfT = thick / 2;
  for (int i = 0; i <= len; i++) {
    int yCur = yTopSeg + i;
    int indent = 0;
    if (i < halfT) indent = halfT - i;
    else if (i > len - halfT) indent = i - (len - halfT);
    int sl = getSlantOffset(yCur, yTop, totalH, totalSlant);
    int wCur = thick - 2 * indent;
    if (wCur > 0) {
      gfx->drawFastHLine(xRectCenter - halfT + indent + sl, yCur, wCur, col);
    }
  }
}

// Diagonálny segment pre R a N v rovnakej zošikmenej sústave
void drawDiagUniform(int x0Rect, int y0, int x1Rect, int y1, int thick, int yTop, int totalH, int totalSlant, uint16_t col) {
  int dyTotal = y1 - y0;
  if (dyTotal <= 0) return;
  int halfT = thick / 2;
  for (int i = 0; i <= dyTotal; i++) {
    int yCur = y0 + i;
    int indent = 0;
    if (i < halfT) indent = halfT - i;
    else if (i > dyTotal - halfT) indent = i - (dyTotal - halfT);
    int xBase = x0Rect + ((x1Rect - x0Rect) * i) / dyTotal;
    int sl = getSlantOffset(yCur, yTop, totalH, totalSlant);
    int wCur = thick - 2 * indent;
    if (wCur > 0) {
      gfx->drawFastHLine(xBase - halfT + indent + sl, yCur, wCur, col);
    }
  }
}

void drawRallyGear(char c, int x, int y, int w, int h, uint16_t activeCol) {
  int t = 18;       // Hrúbka každého segmentu (párne číslo pre presnú symetriu)
  int halfT = t / 2;
  int gap = 4;      // Identická medzera 4 px medzi všetkými segmentmi
  int slant = 14;   // Celkové zošikmenie znaku
  int halfH = h / 2;

  // Pravouhlé súradnice pred aplikovaním jednotného sklonu
  int xLeftCenter  = x + halfT;
  int xRightCenter = x + w - halfT;

  int yTopCenter = y + halfT;
  int yMidCenter = y + halfH;
  int yBotCenter = y + h - halfT;

  // Dĺžky vodorovných a zvislých segmentov vypočítané s rovnakým odstupom (halfT + gap) od stredu uzlov
  int hLeft  = xLeftCenter + gap;
  int hLen   = (xRightCenter - xLeftCenter) - 2 * gap;

  int vTopY  = yTopCenter + gap;
  int vTopH  = (yMidCenter - yTopCenter) - 2 * gap;

  int vBotY  = yMidCenter + gap;
  int vBotH  = (yBotCenter - yMidCenter) - 2 * gap;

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

  // Vodorovné segmenty (A, G, D)
  drawHSegUniform(hLeft, yTopCenter, hLen, t, y, h, slant, a ? activeCol : CP_OFFSEG);
  drawHSegUniform(hLeft, yMidCenter, hLen, t, y, h, slant, g ? activeCol : CP_OFFSEG);
  drawHSegUniform(hLeft, yBotCenter, hLen, t, y, h, slant, d ? activeCol : CP_OFFSEG);

  // Zvislé segmenty (F, B, E, C)
  drawVSegUniform(xLeftCenter,  vTopY, vTopH, t, y, h, slant, f  ? activeCol : CP_OFFSEG);
  drawVSegUniform(xRightCenter, vTopY, vTopH, t, y, h, slant, b  ? activeCol : CP_OFFSEG);
  drawVSegUniform(xLeftCenter,  vBotY, vBotH, t, y, h, slant, e  ? activeCol : CP_OFFSEG);
  drawVSegUniform(xRightCenter, vBotY, vBotH, t, y, h, slant, cc ? activeCol : CP_OFFSEG);

  // Diagonály pre R a N s rovnakým odstupom
  if (diagR) {
    drawDiagUniform(xLeftCenter + halfT + 14, yMidCenter + halfT + 4,
                    xRightCenter - halfT - 2, yBotCenter + halfT - 2,
                    t - 2, y, h, slant, activeCol);
  }
  if (diagN) {
    drawDiagUniform(xLeftCenter + halfT + 5,  yTopCenter + halfT + 5,
                    xRightCenter - halfT - 5, yBotCenter - halfT - 5,
                    t - 2, y, h, slant, activeCol);
  }
}

// --- RÝCHLE PREKRESLENIE IBA VONKAJŠIEHO PLNÉHO RÁMU (8 px) ---
void updateBorderOnly(uint16_t borderCol) {
  if (borderCol == lastBorderCol) return;
  lastBorderCol = borderCol;

  gfx->fillRect(0, 0, 172, 8, borderCol);
  gfx->fillRect(0, 312, 172, 8, borderCol);
  gfx->fillRect(0, 8, 8, 304, borderCol);
  gfx->fillRect(164, 8, 8, 304, borderCol);
  gfx->drawRect(8, 8, 156, 304, CP_MAGENTA);
  gfx->flush();
}

void drawCyberFrame(uint16_t accentColor, const char* headerText) {
  lastBorderCol = accentColor;
  gfx->fillScreen(accentColor);
  gfx->fillRect(8, 8, 156, 304, CP_BG);
  gfx->drawRect(8, 8, 156, 304, CP_MAGENTA);

  gfx->fillRect(14, 14, 144, 22, CP_DARKCYAN);
  gfx->setTextSize(1);
  gfx->setTextColor(CP_CYAN);
  gfx->setCursor(20, 21);
  gfx->print(headerText);

  gfx->fillRect(15, 256, 38, 5, CP_MAGENTA);
  gfx->fillRect(57, 256, 16, 5, CP_CYAN);
  gfx->fillRect(119, 256, 38, 5, CP_MAGENTA);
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
  if (isDemo) {
    drawCyberFrame(CP_GREEN, "DEMO//SIM.MODE");
    gfx->fillCircle(148, 25, 4, CP_YELLOW);
  } else {
    drawCyberFrame(CP_GREEN, "SYS//DQ250.CAN");
    gfx->fillCircle(148, 25, 4, CP_GREEN);
  }
  gfx->flush();
}

void updateGearUI(String gear, String mode, uint16_t mainColor) {
  if (gear == lastGear && mode == lastMode) return;
  lastGear = gear;
  lastMode = mode;

  gfx->fillRect(14, 41, 144, 212, CP_BG);

  char gChar = gear.length() > 0 ? gear.charAt(0) : '-';
  drawRallyGear(gChar, 22, 50, 114, 192, mainColor);

  gfx->fillRect(14, 264, 144, 40, CP_BG);
  gfx->setTextSize(3);
  gfx->setTextColor(CP_YELLOW);
  int modeX = (172 - ((int)mode.length() * 18)) / 2;
  gfx->setCursor(max(12, modeX), 273);
  gfx->print(mode);

  gfx->flush();
}



// Dekódovanie CAN správ z DQ250 (0x540) a ME7.5 motora (0x280 - RPM) cez Vgate ATMA
void parseVgateCanLine(String line) {
  line.trim();
  line.replace(" ", "");

  // 1. Otáčky motora z ME7.5 (CAN ID 0x280, Byte 2 a Byte 3)
  if (line.startsWith("280") && line.length() >= 11) {
    uint8_t b2 = (uint8_t)strtol(line.substring(7, 9).c_str(), NULL, 16);
    uint8_t b3 = (uint8_t)strtol(line.substring(9, 11).c_str(), NULL, 16);
    int rpm = ((b3 * 256) + b2) / 4;
    updateBorderOnly(getRpmBorderColor(rpm));
    return;
  }

  // 2. Zaradený stupeň a režim prevodovky z DQ250 (CAN ID 0x540)
  if (!line.startsWith("540") || line.length() < 11) return;

  uint8_t b1 = (uint8_t)strtol(line.substring(5, 7).c_str(), NULL, 16);
  uint8_t b3 = (uint8_t)strtol(line.substring(9, 11).c_str(), NULL, 16);

  uint8_t gearNib = b3 & 0x0F;
  uint8_t modeNib = (b1 >> 4) & 0x0F;

  setReverseLight(gearNib == 7);

  String modeText = "D";
  uint16_t modeColor = CP_CYAN;

  if (modeNib == 0x06)      { modeText = "S"; modeColor = CP_MAGENTA; }
  else if (modeNib == 0x07) { modeText = "M"; modeColor = CP_YELLOW;  }

  switch (gearNib) {
    case 1: case 2: case 3: case 4: case 5: case 6:
      updateGearUI(String(gearNib), modeText, modeColor);
      break;
    case 7: updateGearUI("R", "R", CP_RED);    break;
    case 8: updateGearUI("P", "P", CP_GREEN);  break;
    case 9: updateGearUI("N", "N", CP_YELLOW); break;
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

  showBleStatus("ONLINE", devName.c_str(), "Sync CAN 540 + 280...", CP_GREEN);
  delay(400);

  // Filter nastavený tak, aby Vgate prepúšťal iba ID 0x540 (DSG) a ID 0x280 (RPM motora)
  sendObdCommand("ATZ");      delay(600);
  sendObdCommand("ATE0");     delay(150);
  sendObdCommand("ATL0");     delay(150);
  sendObdCommand("ATS0");     delay(150);
  sendObdCommand("ATH1");     delay(150);
  sendObdCommand("ATSP6");    delay(150);
  sendObdCommand("ATCAF0");   delay(150);
  sendObdCommand("ATCF200");  delay(150);
  sendObdCommand("ATCM03F");  delay(150);

  drawGaugeFrame(false);
  updateGearUI("-", "-", CP_CYAN);

  sendObdCommand("ATMA");
  return true;
}

// --- POMALŠIA FYZIKÁLNA SIMULÁCIA RADENIA PODĽA OTÁČOK V DEMO REŽIME ---
void runDemoSimulation() {
  unsigned long now = millis();
  if (now - lastDemoTick < 60) return; // Pomalší krok simulácie (cca 16x za sekundu)
  lastDemoTick = now;

  // Fáza 0: P (voľnobeh 900 RPM)
  if (demoPhase == 0) {
    demoRpm = 900;
    updateGearUI("P", "P", CP_GREEN);
    if (now - phaseTimer > 2000) { demoPhase = 1; phaseTimer = now; }
  }
  // Fáza 1: R (cúvanie 1400 RPM)
  else if (demoPhase == 1) {
    demoRpm = 1400;
    updateGearUI("R", "R", CP_RED);
    if (now - phaseTimer > 2000) { demoPhase = 2; phaseTimer = now; }
  }
  // Fáza 2: N (voľnobeh 950 RPM)
  else if (demoPhase == 2) {
    demoRpm = 950;
    updateGearUI("N", "N", CP_YELLOW);
    if (now - phaseTimer > 1800) { demoPhase = 3; demoGear = 1; demoRpm = 1800; }
  }
  // Fáza 3: DRIVE (plynulé radenie hore 1 -> 6)
  else if (demoPhase == 3) {
    demoRpm += 110;
    if (demoRpm >= 6600) {
      if (demoGear < 6) {
        demoGear++;
        demoRpm = 3200;
      } else {
        demoPhase = 4;
        demoRpm = 6200;
      }
    }
    updateGearUI(String(demoGear), "D", CP_CYAN);
  }
  // Fáza 4: SPORT (plynulé podraďovanie 6 -> 1 s medziplynom)
  else if (demoPhase == 4) {
    demoRpm -= 95;
    if (demoRpm <= 2800) {
      if (demoGear > 1) {
        demoGear--;
        demoRpm = 6400;
      } else {
        demoPhase = 5;
        demoRpm = 2000;
      }
    }
    updateGearUI(String(demoGear), "S", CP_MAGENTA);
  }
  // Fáza 5: MANUAL (radenie 1 -> 6 až po obmedzovač 7800 RPM)
  else if (demoPhase == 5) {
    demoRpm += 135;
    if (demoRpm >= 7800) {
      if (demoGear < 6) {
        demoGear++;
        demoRpm = 4100;
      } else {
        demoPhase = 0;
        phaseTimer = now;
      }
    }
    updateGearUI(String(demoGear), "M", CP_YELLOW);
  }

  updateBorderOnly(getRpmBorderColor(demoRpm));
}

void setup() {
  Serial.begin(115200);
  pinMode(REVERSE_RELAY_PIN, OUTPUT);
  setReverseLight(false);

  ledcAttach(LCD_BL, 5000, 8);
  ledcWrite(LCD_BL, 128);

  gfx->begin();
  showBleStatus("BOOTING", "CyberHUD v2.0", "Rele spiatocky: PIN 4", CP_CYAN);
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
      demoPhase = 0;
      demoRpm = 900;
      phaseTimer = millis();
      setReverseLight(false);

      drawGaugeFrame(true);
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

  // 2. Demo režim (reálna simulácia radenia + zmena farby rámu podľa RPM)
  if (demoMode && !connected) {
    runDemoSimulation();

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

