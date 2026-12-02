#include "config.h"

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(300);
  Serial.println();
  Serial.printf("=== UBPD v%s ===\n", UBPD_VERSION);

  hardwareInit();
  buzzerInit();
  buzzerBootPulse(BOOT_VIBRO_MS);   // вибро при включении (3 с) - не ждёт остальной загрузки
  displayInit();
  sdInit();
  scriptInit();     // SPIFFS-раздел со сценариями (SD может быть больна)
  uiInit();
  storageLoad();
  buzzerApplyIdle();
  BLEDevice::init("UBPD");
  classicInit();   // имя UBPD по классике + режим "виден и принимает подключения"
  splashScreen();
  toast(sdCardInfo(), 2500);

#if SERIAL_CONTROL
  Serial.println("[i] Serial: u=UP d=DOWN o=OK b=BACK (или стрелки Enter/Esc)");
#endif
}

void loop() {
  pollButtons();
  pollSerialControl();
  pollLed();
  buzzerTick();
  uiLoop();
}
