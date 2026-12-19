#include <Arduino.h>
#include <nrf.h>
#include <CayenneLPP.h>
#include "Adafruit_EPD.h"
#include "RadioLib.h"
#include "t_echo_lite_config.h"
#include "Display_Fonts.h"
#include "Adafruit_SHT31.h"
#include "ttn_config.h"

const uint32_t WDT_TIMEOUT_SECONDS = 60;
const uint32_t WDT_RELOAD_MAGIC = 0x6E524635UL;
bool wdtEnabled = false;
uint32_t resetReason = 0;

void watchdogInit(uint32_t seconds) {
  NRF_WDT->CONFIG = (WDT_CONFIG_SLEEP_Run << WDT_CONFIG_SLEEP_Pos) | (WDT_CONFIG_HALT_Pause << WDT_CONFIG_HALT_Pos);
  NRF_WDT->CRV = (seconds * 32768UL) - 1UL;
  NRF_WDT->RREN = WDT_RREN_RR0_Msk;
  NRF_WDT->TASKS_START = 1;
  wdtEnabled = true;
}

inline void watchdogFeed() {
  if (wdtEnabled) {
    NRF_WDT->RR[0] = WDT_RELOAD_MAGIC;
  }
}

void printAndClearResetReason() {
  resetReason = NRF_POWER->RESETREAS;

  // Direkt wieder quittieren, damit beim nächsten Reset kein alter Grund mitläuft
  if (resetReason != 0) {
    NRF_POWER->RESETREAS = resetReason;
  }

  Serial.printf("RESETREAS: 0x%08lX", (unsigned long)resetReason);

  if (resetReason == 0) {
    Serial.println(" (keine Flags gesetzt / Power-On oder Debug-Maske)");
    return;
  }

  Serial.print(" -> ");
  bool first = true;
  auto appendReason = [&](const char *name) {
    if (!first) Serial.print(", ");
    Serial.print(name);
    first = false;
  };

#ifdef POWER_RESETREAS_RESETPIN_Msk
  if (resetReason & POWER_RESETREAS_RESETPIN_Msk) appendReason("Pin-Reset");
#endif
#ifdef POWER_RESETREAS_DOG_Msk
  if (resetReason & POWER_RESETREAS_DOG_Msk) appendReason("Watchdog (WDT)");
#endif
#ifdef POWER_RESETREAS_SREQ_Msk
  if (resetReason & POWER_RESETREAS_SREQ_Msk) appendReason("Soft-Reset (AIRCR)");
#endif
#ifdef POWER_RESETREAS_LOCKUP_Msk
  if (resetReason & POWER_RESETREAS_LOCKUP_Msk) appendReason("CPU-Lockup");
#endif
#ifdef POWER_RESETREAS_OFF_Msk
  if (resetReason & POWER_RESETREAS_OFF_Msk) appendReason("Wake from System-OFF");
#endif
#ifdef POWER_RESETREAS_LPCOMP_Msk
  if (resetReason & POWER_RESETREAS_LPCOMP_Msk) appendReason("LPCOMP");
#endif
#ifdef POWER_RESETREAS_DIF_Msk
  if (resetReason & POWER_RESETREAS_DIF_Msk) appendReason("Debug-Interface");
#endif
#ifdef POWER_RESETREAS_NFC_Msk
  if (resetReason & POWER_RESETREAS_NFC_Msk) appendReason("NFC-Wake");
#endif
#ifdef POWER_RESETREAS_VBUS_Msk
  if (resetReason & POWER_RESETREAS_VBUS_Msk) appendReason("VBUS");
#endif

  Serial.println();

  return;
}

SPIClass Custom_SPI_0(NRF_SPIM0, SCREEN_MISO, SCREEN_SCLK, SCREEN_MOSI);
Adafruit_SSD1681 display(SCREEN_WIDTH, SCREEN_HEIGHT, SCREEN_DC, SCREEN_RST,
                         SCREEN_CS, SCREEN_SRAM_CS, SCREEN_BUSY, &Custom_SPI_0);

SPIClass Custom_SPI_3(NRF_SPIM3, SX1262_MISO, SX1262_SCLK, SX1262_MOSI);
SX1262 radio = new Module(SX1262_CS, SX1262_DIO1, SX1262_RST, SX1262_BUSY, Custom_SPI_3);

// Instanz für die Sensoren erstellen
Adafruit_SHT31 sht31 = Adafruit_SHT31();  // Globales Objekt SHT31

// trigger battery measurement
bool manualTrigger = false;
bool automaticTrigger = false;
volatile bool KET1_Triggered_Flag = false;

// LoRaWAN-Instanz - sie nutzt das existierende radio-Objekt
LoRaWANNode loraWAN(&radio, &Region, subBand);

bool loRaWAN_started = false;

// CayenneLPP-Objekt erstellen
CayenneLPP lpp(51);

// Zustandsvariablen für die änderungsbasierte Sendung
float lastSentTemp = -999.0;
float lastSentHum = -999.0;

// Heartbeat
static unsigned long lastHeartbeatMillis = 0;
const unsigned long HEARTBEAT_INTERVAL = 20UL * 60UL * 1000UL;  // 20 Minuten

// daily battery measurement
static unsigned long lastDailyBatteryMillis = 0;
const unsigned long DAILY_BATTERY_INTERVAL = 24UL * 60UL * 60UL * 1000UL;  // 24 Stunden

// sensor interval
const unsigned long SENSOR_INTERVAL = 2UL * 60UL * 1000UL;
static unsigned long lastSensorMillis = 0;

// 1st run handling
static bool firstSensorRun = true;
static bool firstHeartbeatDone = false;
static bool firstDailyBatteryDone = false;

// threshold based sending
const float TEMP_THRESHOLD = 0.2;  // Abweichung in °C
const float HUM_THRESHOLD = 1.0;   // Abweichung in %

// Sensor support
bool hasSHT31 = false;

void External_Interrupt_Triggered() {
  KET1_Triggered_Flag = true;
}

void setRfSwitchState(uint8_t state) {
  Serial.println("Switch TX");
  if (state == 1) {  // TX
    digitalWrite(SX1262_RF_VC1, HIGH);
    digitalWrite(SX1262_RF_VC2, LOW);
  } else {  // RX
    digitalWrite(SX1262_RF_VC1, LOW);
    digitalWrite(SX1262_RF_VC2, HIGH);
  }
}

void customDelay(RadioLibTime_t ms) {
  const RadioLibTime_t step = 500;
  RadioLibTime_t remaining = ms;
  while (remaining > 0) {
    watchdogFeed();
    RadioLibTime_t chunk = (remaining > step) ? step : remaining;
    ::delay(chunk);
    remaining -= chunk;
  }
}

void Start_TTN_Join() {
  Serial.println("Initialisiere Radio-Hardware...");

  pinMode(SX1262_SCLK, INPUT_PULLUP);
  pinMode(SX1262_MISO, INPUT_PULLUP);
  pinMode(SX1262_MOSI, INPUT_PULLUP);

  pinMode(SX1262_RST, OUTPUT);
  digitalWrite(SX1262_RST, LOW);
  delay(50);
  digitalWrite(SX1262_RST, HIGH);
  delay(100);

  Custom_SPI_3.begin();

  uint32_t pins[] = { SX1262_RF_VC1, SX1262_RF_VC2, 0, 0, 0 };
  Module::RfSwitchMode_t table[] = {
    { 0, 1 },  // RX Mode
    { 1, 0 },  // TX RFO Mode
    { 1, 0 }   // TX PA Mode
  };

  radio.setRfSwitchTable(pins, table);
  Serial.println("Radio Switch registered!");

  watchdogFeed();
  ConfigLoRa_t config;
  config.frequency = 868;
  radio.tcxoVoltage = 1.6;
  int16_t state = radio.begin(config);

  if (state != RADIOLIB_ERR_NONE) {
    Serial.printf("Fehler Code: %d\n", state);
    return;
  }

  Serial.println("Radio init success!");
  loraWAN.setSleepFunction(customDelay);

  watchdogFeed();
  state = loraWAN.beginOTAA(joinEUI, devEUI, nwkKey, appKey);
  if (state == RADIOLIB_ERR_NONE) {
    Serial.println("OTAA Start OK, verbinde...");
    loraWAN.setDatarate(4);

    state = loraWAN.activateOTAA();
    if (state == RADIOLIB_ERR_NONE || state == RADIOLIB_LORAWAN_NEW_SESSION) {
      Serial.printf("activateOTAA erfolgreich (Code: %d)\n", state);
      Serial.print("[LoRaWAN] DevAddr: ");
      Serial.println((unsigned long)loraWAN.getDevAddr(), HEX);
      loraWAN.setDatarate(5);
      loRaWAN_started = true;
    } else {
      Serial.printf("Fehler bei activateOTAA: %d\n", state);
    }
  } else {
    Serial.printf("Fehler bei beginOTAA: %d\n", state);
  }
}

void setup(void) {
  Serial.begin(115200);

  unsigned long serialWaitStart = millis();
  while (!Serial && (millis() - serialWaitStart < 2000)) {
    delay(10);
  }
  delay(200);

  printAndClearResetReason();
  Serial.flush();

  pinMode(SCREEN_RST, OUTPUT);
  digitalWrite(SCREEN_RST, LOW);
  delay(20);
  digitalWrite(SCREEN_RST, HIGH);
  delay(50);

  pinMode(RT9080_EN, OUTPUT);
  digitalWrite(RT9080_EN, HIGH);

  pinMode(SCREEN_BS1, OUTPUT);
  digitalWrite(SCREEN_BS1, LOW);

  pinMode(SX1262_RF_VC1, OUTPUT);
  pinMode(SX1262_RF_VC2, OUTPUT);

  pinMode(nRF52840_BOOT, INPUT_PULLUP);
  pinMode(LED_1, OUTPUT);
  pinMode(LED_2, OUTPUT);
  digitalWrite(LED_1, HIGH);
  digitalWrite(LED_2, HIGH);

  display.begin();
  display.setRotation(1);
  display.setTextColor(EPD_BLACK);
  display.display();

  Serial.println("BOOT OK");
  Serial.flush();

  // I2C starten
  delay(100);
  Wire.setPins(35, 36);
  Wire.begin();
  Wire.setClock(50000);  // 100 kHz Standard-Modus

  delay(2000);

  Serial.println("Starte I2C-Scanner...");
  Serial.flush();
  byte count = 0;
  for (byte i = 8; i < 120; i++) {
    Wire.beginTransmission(i);
    if (Wire.endTransmission() == 0) {
      Serial.printf("I2C-Gerät gefunden auf Adresse: 0x%02X\n", i);
      count++;
    }
  }
  Serial.printf("Scanner fertig. %d Geräte gefunden.\n", count);
  Serial.flush();

  // Sensor SHT31 initialisieren
  if (!sht31.begin(0x44)) {
    Serial.println("SHT3x nicht gefunden!");
  } else {
    hasSHT31 = true;
    Serial.println("SHT3x bereit.");
  }

  pinMode(BATTERY_ADC_DATA, INPUT);
  pinMode(BATTERY_MEASUREMENT_CONTROL, OUTPUT);
  digitalWrite(BATTERY_MEASUREMENT_CONTROL, LOW);

  attachInterrupt(nRF52840_BOOT, External_Interrupt_Triggered, FALLING);

  analogReference(AR_INTERNAL_3_0);
  analogReadResolution(12);

  watchdogInit(WDT_TIMEOUT_SECONDS);
  watchdogFeed();
}

void handleManualTrigger(bool trigger) {
  if (trigger == false) {
    digitalWrite(LED_2, HIGH);
    digitalWrite(BATTERY_MEASUREMENT_CONTROL, LOW);
    Serial.print("Turn off battery voltage measurement\n");
  } else {
    digitalWrite(LED_2, LOW);
    digitalWrite(BATTERY_MEASUREMENT_CONTROL, HIGH);
    Serial.print("Turn on battery voltage measurement\n");
  }
  delay(5);
}

bool handleLoadMeasurements(float *t, float *h) {
  bool success = false;

  Wire.begin();

  // SHT31 auslesen (Temperatur und Luftfeuchtigkeit)
  if (hasSHT31) {
    *t = sht31.readTemperature();
    *h = sht31.readHumidity();
    success = true;
  }

  return success;
}

float handleDisplayADC(float t, float h) {
  float batteryVoltage = 0.0;

  Custom_SPI_0.end();
  Custom_SPI_0.begin();
  delay(10);

  uint32_t adc = 0;
  if (manualTrigger == true) {
    adc = analogRead(BATTERY_ADC_DATA);
  }
  if (automaticTrigger == true) {
    digitalWrite(BATTERY_MEASUREMENT_CONTROL, HIGH);
    delay(5);
    adc = analogRead(BATTERY_ADC_DATA);
    delay(5);
    digitalWrite(BATTERY_MEASUREMENT_CONTROL, LOW);
  }
  if (adc > 0) {
    batteryVoltage = (((float)adc * ((3000.0 / 4096.0))) / 1000.0) * 2.0;
  }

  display.clearBuffer();

  display.setFont(&FreeSans9pt7b);
  display.setTextSize(2);
  display.setCursor(5, 40);
  display.printf("%.1f C", t);
  display.setCursor(5, 90);
  display.printf("%.1f %%", h);

  display.setTextSize(1);
  display.setCursor(5, 170);
  if (adc > 0) {
    display.printf("Battery: %.03f V", batteryVoltage);
  } else {
    display.printf("%08X%08X", (uint32_t)(devEUI >> 32), (uint32_t)(devEUI & 0xFFFFFFFF));
  }

  display.setCursor(5, 150);
  display.printf("Reset: 0x%08lX", (unsigned long)resetReason);

  display.display();
  delay(10);
  Custom_SPI_0.end();

  if (adc > 0) {
    Serial.print("ADC Value: ");
    Serial.println(adc);
    Serial.printf("Battery Voltage: %.03f V\n", batteryVoltage);
  }

  return batteryVoltage;
}

void handleLoRaSending(float t, float h, float batteryVoltage) {
  lpp.reset();
  if (hasSHT31) {
    lpp.addTemperature(1, t);
    lpp.addRelativeHumidity(2, h);
  }
  if (batteryVoltage > 0) {
    lpp.addAnalogInput(3, batteryVoltage);
  }
  Serial.println("Sende Uplink an TTN...");

  watchdogFeed();
  int16_t state = loraWAN.sendReceive(lpp.getBuffer(), lpp.getSize(), 1);

  if (state == RADIOLIB_ERR_NONE) {
    Serial.println("Uplink erfolgreich gesendet!");
  } else {
    Serial.print("Uplink-Fehler: ");
    Serial.println(state);
  }
}

void loop() {
  watchdogFeed();

  if (!loRaWAN_started) {
    unsigned long startBootWait = millis();
    while (millis() - startBootWait < 2000) {
      waitForEvent();
    }
    Serial.println("Starte LoRaWAN-Join jetzt...");
    Start_TTN_Join();
  }

  if (KET1_Triggered_Flag == true) {
    unsigned long debounceStart = millis();
    while (millis() - debounceStart < 300) {
      waitForEvent();
    }

    KET1_Triggered_Flag = false;
    Serial.println("KEY1_Triggered");
    manualTrigger = !manualTrigger;

    firstSensorRun = true;
  }

  unsigned long currentMillis = millis();
  if (firstSensorRun || (currentMillis - lastSensorMillis >= SENSOR_INTERVAL)) {
    firstSensorRun = false;
    lastSensorMillis = currentMillis;

    handleManualTrigger(manualTrigger);

    automaticTrigger = false;
    if (!firstDailyBatteryDone) {
      lastDailyBatteryMillis = currentMillis;
      firstDailyBatteryDone = true;
    } else if (currentMillis - lastDailyBatteryMillis >= DAILY_BATTERY_INTERVAL) {
      automaticTrigger = true;
      lastDailyBatteryMillis = currentMillis;
    }

    float t = -999;
    float h = -999;
    bool success = handleLoadMeasurements(&t, &h);
    Serial.printf("Sensor-Messwerte -> T: %.2f, H: %.2f\n", t, h);

    if (!isnan(t)) {
      float battVoltage = handleDisplayADC(t, h);

      if (loRaWAN_started) {
        bool sendReasonTempChange = (fabsf(t - lastSentTemp) >= TEMP_THRESHOLD);
        bool sendReasonHumChange = (fabsf(h - lastSentHum) >= HUM_THRESHOLD);
        bool sendReasonHeartbeat = firstHeartbeatDone && (currentMillis - lastHeartbeatMillis >= HEARTBEAT_INTERVAL);

        if (sendReasonTempChange || sendReasonHumChange || sendReasonHeartbeat || manualTrigger || automaticTrigger) {
          handleLoRaSending(t, h, battVoltage);

          lastSentTemp = t;
          lastSentHum = h;

          lastHeartbeatMillis = currentMillis;
          firstHeartbeatDone = true;
        } else {
          Serial.println("Skip sending Uplink to TTN - no change in measurements.");
        }
      }
    }
  }

  delay(1000);

  watchdogFeed();
}
