#include "config.h"
#include <BLEHIDDevice.h>
#include <BLE2902.h>

// ==================== BLE HID (HOGP) ====================
// ESP32 притворяется Bluetooth-клавиатурой, мышью и медиапультом: телефон или
// ПК видит обычное BLE-HID-устройство (то же, что BT-клавиатура) и пишет в него
// текст, двигает курсор, жмёт play/next.
//
// Отправляем через Bluedroid-стек Arduino-библиотекой (BLEHIDDevice): она уже
// собирает обязательные сервисы 0x180A/0x1812/0x180F и дескрипторы отчётов.
// Своя GATT-таблица тут не нужна и только добавила бы рисков.
//
// Только для СВОИХ устройств: характеристики отчётов созданы с правами
// "только после шифрования", поэтому хост обязан сначала сопрячься (Just Works,
// без PIN). Сосед по эфиру подключиться и что-то нажимать не сможет.
//
// Отчёты (report map):
//   ID 1 - клавиатура: 8 байт [модификаторы][резерв][6 кодов клавиш]
//   ID 2 - мышь:       4 байта [кнопки][X][Y][колесо]
//   ID 3 - consumer:   2 байта, 16-битный usage (play/next/mute/громкость)

#define HID_RPT_KBD 1
#define HID_RPT_MOUSE 2
#define HID_RPT_CONSUMER 3

// Время "нажатия" в мс: столько клавиша держится в отчёте до отпускания.
#define HID_TAP_MS 8
#define HID_MEDIA_MS 12
#define HID_ADV_RETRY_MS 700
#define HID_ENC_RETRY_MS 1500

// Модификаторы HID (биты первого байта отчёта клавиатуры).
#define MOD_LCTRL 0x01
#define MOD_LSHIFT 0x02
#define MOD_LALT 0x04
#define MOD_LGUI 0x08
#define MOD_RCTRL 0x10
#define MOD_RSHIFT 0x20
#define MOD_RALT 0x40

static BLEServer *sServer = nullptr;
static BLEHIDDevice *sHid = nullptr;
static BLECharacteristic *sKbd = nullptr;
static BLECharacteristic *sKbdOut = nullptr;
static BLECharacteristic *sMouse = nullptr;
static BLECharacteristic *sCons = nullptr;

static volatile bool sReady = false;
static volatile bool sConnected = false;
static volatile bool sEncrypted = false;
static volatile bool sAdvOn = false;
static volatile bool sWantAdv = false;
static uint16_t sConnId = 0;
static uint16_t sMtu = 23;
static char sPeer[24] = "";

// Отложенное отпускание: hidKey() отправляет нажатие и планирует отпускание,
// чтобы не блокировать цикл delay()-ом.
enum HidRel : uint8_t { REL_NONE = 0, REL_KEY, REL_MEDIA, REL_MOUSE };
static uint8_t sRelKind = REL_NONE;
static uint32_t sRelAt = 0;
static uint8_t sHeldMod = 0;      // зажатые модификаторы (команда hold)
static uint8_t sMouseBtn = 0;     // зажатые кнопки мыши
static uint32_t sAdvAt = 0;
static uint32_t sEncAt = 0;
static bool sEncWanted = false;
static esp_bd_addr_t sPeerBda = {0};

// Очередь на печать текста: демо на экране HID и любые внешние вызовы.
static char sAsync[96] = "";
static uint16_t sAsyncPos = 0;
static bool sAsyncOn = false;
static uint32_t sAsyncAt = 0;

// ==================== REPORT MAP ====================
// Одна карта на всё: клавиатура + мышь + consumer. Хост читает её один раз и
// понимает, как разбирать отчёты по report ID.
static const uint8_t HID_REPORT_MAP[] = {
  // ---------- Клавиатура, report ID 1 ----------
  0x05, 0x01,        // Usage Page (Generic Desktop)
  0x09, 0x06,        // Usage (Keyboard)
  0xA1, 0x01,        // Collection (Application)
  0x85, HID_RPT_KBD, //   Report ID (1)
  0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
  0x19, 0xE0,        //   Usage Minimum (224 - левый Ctrl)
  0x29, 0xE7,        //   Usage Maximum (231 - правый GUI)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x01,        //   Logical Maximum (1)
  0x75, 0x01,        //   Report Size (1)
  0x95, 0x08,        //   Report Count (8)
  0x81, 0x02,        //   Input (Data,Var,Abs) - 8 бит модификаторов
  0x95, 0x01,        //   Report Count (1)
  0x75, 0x08,        //   Report Size (8)
  0x81, 0x01,        //   Input (Const) - резервный байт
  0x95, 0x05,        //   Report Count (5) - светодиоды (Caps/Num/Scroll)
  0x75, 0x01,        //   Report Size (1)
  0x05, 0x08,        //   Usage Page (LEDs)
  0x19, 0x01,        //   Usage Minimum (1)
  0x29, 0x05,        //   Usage Maximum (5)
  0x91, 0x02,        //   Output (Data,Var,Abs)
  0x95, 0x01,        //   Report Count (1)
  0x75, 0x03,        //   Report Size (3)
  0x91, 0x01,        //   Output (Const) - добивка до байта
  0x95, 0x06,        //   Report Count (6) - сами клавиши
  0x75, 0x08,        //   Report Size (8)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x65,        //   Logical Maximum (101)
  0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
  0x19, 0x00,        //   Usage Minimum (0)
  0x29, 0x65,        //   Usage Maximum (101)
  0x81, 0x00,        //   Input (Data,Array)
  0xC0,              // End Collection

  // ---------- Мышь, report ID 2 ----------
  0x05, 0x01,           // Usage Page (Generic Desktop)
  0x09, 0x02,           // Usage (Mouse)
  0xA1, 0x01,           // Collection (Application)
  0x85, HID_RPT_MOUSE,  //   Report ID (2)
  0x09, 0x01,           //   Usage (Pointer)
  0xA1, 0x00,           //   Collection (Physical)
  0x05, 0x09,           //     Usage Page (Button)
  0x19, 0x01,           //     Usage Minimum (1)
  0x29, 0x03,           //     Usage Maximum (3)
  0x15, 0x00,           //     Logical Minimum (0)
  0x25, 0x01,           //     Logical Maximum (1)
  0x95, 0x03,           //     Report Count (3)
  0x75, 0x01,           //     Report Size (1)
  0x81, 0x02,           //     Input (Data,Var,Abs) - ЛКМ/ПКМ/средняя
  0x95, 0x01,           //     Report Count (1)
  0x75, 0x05,           //     Report Size (5)
  0x81, 0x01,           //     Input (Const)
  0x05, 0x01,           //     Usage Page (Generic Desktop)
  0x09, 0x30,           //     Usage (X)
  0x09, 0x31,           //     Usage (Y)
  0x09, 0x38,           //     Usage (Wheel)
  0x15, 0x81,           //     Logical Minimum (-127)
  0x25, 0x7F,           //     Logical Maximum (127)
  0x75, 0x08,           //     Report Size (8)
  0x95, 0x03,           //     Report Count (3)
  0x81, 0x06,           //     Input (Data,Var,Rel)
  0xC0,                 //   End Collection
  0xC0,                 // End Collection

  // ---------- Consumer (медиа), report ID 3 ----------
  0x05, 0x0C,              // Usage Page (Consumer)
  0x09, 0x01,              // Usage (Consumer Control)
  0xA1, 0x01,              // Collection (Application)
  0x85, HID_RPT_CONSUMER,  //   Report ID (3)
  0x15, 0x00,              //   Logical Minimum (0)
  0x26, 0xFF, 0x03,        //   Logical Maximum (1023)
  0x19, 0x00,              //   Usage Minimum (0)
  0x2A, 0xFF, 0x03,        //   Usage Maximum (1023)
  0x75, 0x10,              //   Report Size (16)
  0x95, 0x01,              //   Report Count (1)
  0x81, 0x00,              //   Input (Data,Array) - 16-битный код кнопки
  0xC0                     // End Collection
};

// ==================== СОБЫТИЯ СЕРВЕРА ====================
class HidServerCb : public BLEServerCallbacks {
  void onConnect(BLEServer *s) override { (void)s; }
  void onConnect(BLEServer *s, esp_ble_gatts_cb_param_t *p) override {
    sConnected = true;
    sEncrypted = false;
    sConnId = p->connect.conn_id;
    memcpy(sPeerBda, p->connect.remote_bda, 6);
    snprintf(sPeer, sizeof(sPeer), "%02X:%02X:%02X:%02X:%02X:%02X",
             sPeerBda[0], sPeerBda[1], sPeerBda[2], sPeerBda[3], sPeerBda[4], sPeerBda[5]);
    sEncWanted = true;
    sEncAt = 0;
    (void)s;
  }
  void onDisconnect(BLEServer *s) override {
    sConnected = false;
    sEncrypted = false;
    sEncWanted = false;
    sMtu = 23;
    sAdvAt = millis() + HID_ADV_RETRY_MS;
    (void)s;
  }
  void onMtuChanged(BLEServer *s, esp_ble_gatts_cb_param_t *param) override {
    sMtu = param->mtu.mtu;
    (void)s;
  }
};

// ==================== СОПРЯЖЕНИЕ (Just Works) ====================
class HidSecurityCb : public BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 123456; }
  void onPassKeyNotify(uint32_t pass_key) override { (void)pass_key; }
  bool onSecurityRequest() override { return true; }
  bool onConfirmPIN(uint32_t pin) override { (void)pin; return true; }
  void onAuthenticationComplete(esp_ble_auth_cmpl_t cmpl) override {
    sEncrypted = cmpl.success;
    if (cmpl.success) sEncWanted = false;
    Serial.printf("[HID] сопряжение: %s\n", cmpl.success ? "ok" : "нет");
  }
};

// ==================== ОТПРАВКА ОТЧЁТОВ ====================
static void kbdSend(uint8_t mod, const uint8_t *keys, uint8_t n) {
  if (!sKbd) return;
  uint8_t r[9] = {HID_RPT_KBD, mod, 0, 0, 0, 0, 0, 0, 0};
  for (uint8_t i = 0; i < n && i < 6; i++) r[3 + i] = keys[i];
  sKbd->setValue(r, sizeof(r));
  sKbd->notify();
}

static void kbdRelease() {
  sHeldMod = 0;
  uint8_t none[6] = {0};
  kbdSend(0, none, 0);
}

static void mouseSend(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel) {
  if (!sMouse) return;
  uint8_t r[5] = {HID_RPT_MOUSE, buttons, (uint8_t)dx, (uint8_t)dy, (uint8_t)wheel};
  sMouse->setValue(r, sizeof(r));
  sMouse->notify();
}

static void consumerSend(uint16_t usage) {
  if (!sCons) return;
  uint8_t r[3] = {HID_RPT_CONSUMER, (uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  sCons->setValue(r, sizeof(r));
  sCons->notify();
}

// ==================== КЛАВИШИ: ИМЕНА И РАСКЛАДКА ====================
struct KeyName {
  const char *name;
  uint8_t usage;
};

static const KeyName KEY_NAMES[] = {
  {"enter", 0x28}, {"return", 0x28}, {"esc", 0x29}, {"escape", 0x29},
  {"backspace", 0x2A}, {"bksp", 0x2A}, {"tab", 0x2B}, {"space", 0x2C},
  {"minus", 0x2D}, {"equal", 0x2E}, {"leftbracket", 0x2F}, {"rightbracket", 0x30},
  {"backslash", 0x31}, {"semicolon", 0x33}, {"quote", 0x34}, {"grave", 0x35},
  {"comma", 0x36}, {"dot", 0x37}, {"slash", 0x38}, {"capslock", 0x39},
  {"f1", 0x3A}, {"f2", 0x3B}, {"f3", 0x3C}, {"f4", 0x3D}, {"f5", 0x3E},
  {"f6", 0x3F}, {"f7", 0x40}, {"f8", 0x41}, {"f9", 0x42}, {"f10", 0x43},
  {"f11", 0x44}, {"f12", 0x45}, {"printscreen", 0x46}, {"scrolllock", 0x47},
  {"pause", 0x48}, {"insert", 0x49}, {"ins", 0x49}, {"home", 0x4A},
  {"pgup", 0x4B}, {"pageup", 0x4B}, {"delete", 0x4C}, {"del", 0x4C},
  {"end", 0x4D}, {"pgdn", 0x4E}, {"pagedown", 0x4E},
  {"right", 0x4F}, {"left", 0x50}, {"down", 0x51}, {"up", 0x52},
  {"numlock", 0x53}, {"kpenter", 0x58}, {"application", 0x65}, {"menu", 0x65},
  {"playpause", 0x00},   // ниже перехватывается как медиа
};

#define KEY_NAME_COUNT (sizeof(KEY_NAMES) / sizeof(KEY_NAMES[0]))

// Модификаторы: имя -> бит.
uint8_t modBit(const char *n) {
  if (!strcmp(n, "ctrl") || !strcmp(n, "control") || !strcmp(n, "lctrl")) return MOD_LCTRL;
  if (!strcmp(n, "rctrl")) return MOD_RCTRL;
  if (!strcmp(n, "shift") || !strcmp(n, "lshift")) return MOD_LSHIFT;
  if (!strcmp(n, "rshift")) return MOD_RSHIFT;
  if (!strcmp(n, "alt") || !strcmp(n, "lalt")) return MOD_LALT;
  if (!strcmp(n, "ralt") || !strcmp(n, "altgr")) return MOD_RALT;
  if (!strcmp(n, "win") || !strcmp(n, "gui") || !strcmp(n, "super") || !strcmp(n, "cmd")) return MOD_LGUI;
  return 0;
}

// Печатный ASCII -> (модификатор, код клавиши) в раскладке US.
// Кириллицу сюда не пускаем: раскладка хоста нам неизвестна, поэтому текст
// перед печатью транслитерируется (см. hidTextTranslit).
bool hidAsciiKey(char c, uint8_t *mod, uint8_t *usage) {
  *mod = 0;
  if (c >= 'a' && c <= 'z') { *usage = (uint8_t)(0x04 + (c - 'a')); return true; }
  if (c >= 'A' && c <= 'Z') { *mod = MOD_LSHIFT; *usage = (uint8_t)(0x04 + (c - 'A')); return true; }
  if (c >= '1' && c <= '9') { *usage = (uint8_t)(0x1E + (c - '1')); return true; }
  switch (c) {
    case '0': *usage = 0x27; return true;
    case ' ': *usage = 0x2C; return true;
    case '\n': *usage = 0x28; return true;
    case '\t': *usage = 0x2B; return true;
    case '!': *mod = MOD_LSHIFT; *usage = 0x1E; return true;
    case '@': *mod = MOD_LSHIFT; *usage = 0x1F; return true;
    case '#': *mod = MOD_LSHIFT; *usage = 0x20; return true;
    case '$': *mod = MOD_LSHIFT; *usage = 0x21; return true;
    case '%': *mod = MOD_LSHIFT; *usage = 0x22; return true;
    case '^': *mod = MOD_LSHIFT; *usage = 0x23; return true;
    case '&': *mod = MOD_LSHIFT; *usage = 0x24; return true;
    case '*': *mod = MOD_LSHIFT; *usage = 0x25; return true;
    case '(': *mod = MOD_LSHIFT; *usage = 0x26; return true;
    case ')': *mod = MOD_LSHIFT; *usage = 0x27; return true;
    case '-': *usage = 0x2D; return true;
    case '_': *mod = MOD_LSHIFT; *usage = 0x2D; return true;
    case '=': *usage = 0x2E; return true;
    case '+': *mod = MOD_LSHIFT; *usage = 0x2E; return true;
    case '[': *usage = 0x2F; return true;
    case '{': *mod = MOD_LSHIFT; *usage = 0x2F; return true;
    case ']': *usage = 0x30; return true;
    case '}': *mod = MOD_LSHIFT; *usage = 0x30; return true;
    case '\\': *usage = 0x31; return true;
    case '|': *mod = MOD_LSHIFT; *usage = 0x31; return true;
    case ';': *usage = 0x33; return true;
    case ':': *mod = MOD_LSHIFT; *usage = 0x33; return true;
    case '\'': *usage = 0x34; return true;
    case '"': *mod = MOD_LSHIFT; *usage = 0x34; return true;
    case '`': *usage = 0x35; return true;
    case '~': *mod = MOD_LSHIFT; *usage = 0x35; return true;
    case ',': *usage = 0x36; return true;
    case '<': *mod = MOD_LSHIFT; *usage = 0x36; return true;
    case '.': *usage = 0x37; return true;
    case '>': *mod = MOD_LSHIFT; *usage = 0x37; return true;
    case '/': *usage = 0x38; return true;
    case '?': *mod = MOD_LSHIFT; *usage = 0x38; return true;
    default: return false;
  }
}

// Имя клавиши из скрипта -> код. Возвращает 0xFF, если имя неизвестно.
uint8_t hidKeyByName(const char *name) {
  for (size_t i = 0; i < KEY_NAME_COUNT; i++) {
    if (!strcasecmp(name, KEY_NAMES[i].name)) return KEY_NAMES[i].usage;
  }
  // одна буква/цифра тоже годится: key a, key 5
  uint8_t mod = 0, usage = 0;
  if (name[1] == 0 && hidAsciiKey(name[0], &mod, &usage)) return usage;
  return 0xFF;
}

// ==================== ТЕКСТ: ТРАНСЛИТЕРАЦИЯ ====================
// Прибор печатает в US-раскладке. Если хост настроен на русскую раскладку,
// латиница ляжет "не теми" буквами, но ничего не сломается - поэтому
// кириллицу переводим в латиницу, чтобы текст хотя бы читался.
static const char *cyrTranslit(uint16_t cp) {
  switch (cp) {
    case 0x430: return "a";  case 0x431: return "b";  case 0x432: return "v";
    case 0x433: return "g";  case 0x434: return "d";  case 0x435: return "e";
    case 0x451: return "e";  case 0x436: return "zh"; case 0x437: return "z";
    case 0x438: return "i";  case 0x439: return "y";  case 0x43A: return "k";
    case 0x43B: return "l";  case 0x43C: return "m";  case 0x43D: return "n";
    case 0x43E: return "o";  case 0x43F: return "p";  case 0x440: return "r";
    case 0x441: return "s";  case 0x442: return "t";  case 0x443: return "u";
    case 0x444: return "f";  case 0x445: return "h";  case 0x446: return "ts";
    case 0x447: return "ch"; case 0x448: return "sh"; case 0x449: return "sch";
    case 0x44A: return "'";  case 0x44B: return "y";  case 0x44C: return "'";
    case 0x44D: return "e";  case 0x44E: return "yu"; case 0x44F: return "ya";
    default: return "?";
  }
}

static const char *cyrTranslitUpper(uint16_t cp) {
  if (cp < 0x410 || cp > 0x42F) return nullptr;
  static char buf[6];
  const char *low = cyrTranslit((uint16_t)(cp + 0x20));
  snprintf(buf, sizeof(buf), "%c%s", (char)toupper((unsigned char)low[0]), low + 1);
  return buf;
}

// UTF-8 строка -> ASCII с транслитерацией. Не больше max-1 символов.
void hidTextTranslit(const char *in, char *out, size_t maxLen) {
  size_t o = 0;
  const uint8_t *p = (const uint8_t *)in;
  while (*p && o + 2 < maxLen) {
    uint16_t cp = *p;
    if (cp >= 0xF0) { p++; continue; }
    if (cp >= 0xE0) { cp = ((cp & 0x0F) << 12); p++; if (*p) cp |= ((*p & 0x3F) << 6); p++; if (*p) cp |= (*p & 0x3F); p++; }
    else if (cp >= 0xC0) { cp = ((cp & 0x1F) << 6); p++; if (*p) cp |= (*p & 0x3F); p++; }
    else { p++; }
    if (cp < 0x80) {
      out[o++] = (char)cp;
      continue;
    }
    const char *tr = cyrTranslitUpper(cp);
    if (!tr) tr = cyrTranslit(cp);
    while (*tr && o + 2 < maxLen) out[o++] = *tr++;
  }
  out[o] = 0;
}

// ==================== ПУБЛИЧНОЕ API ====================
bool hidInit() {
  if (sReady) return true;
  Serial.println("[i] HID: поднимаю BLE-клавиатуру");

  if (!BLEDevice::getInitialized()) BLEDevice::init("UBPD");

  sServer = BLEDevice::createServer();
  if (!sServer) {
    setError("HID: нет BLE-сервера");
    return false;
  }
  sServer->setCallbacks(new HidServerCb());

  sHid = new BLEHIDDevice(sServer);
  // manufacturer(std::string) пишет в характеристику, которую сначала надо
  // создать: manufacturer() создаёт 0x2A29 и возвращает её.
  sHid->manufacturer();
  sHid->manufacturer("UBPD");
  sHid->pnp(0x02, 0x0A5C, 0x0001, 0x0100);   // Bluetooth SIG, vendor/product
  sHid->hidInfo(0x00, 0x02);                 // страна 0, "normally connectable"
  sHid->reportMap((uint8_t *)HID_REPORT_MAP, sizeof(HID_REPORT_MAP));

  sKbd = sHid->inputReport(HID_RPT_KBD);
  sKbdOut = sHid->outputReport(HID_RPT_KBD);
  sMouse = sHid->inputReport(HID_RPT_MOUSE);
  sCons = sHid->inputReport(HID_RPT_CONSUMER);

  sHid->startServices();

  // Just Works: без PIN, но с бондингом. Без бондинга телефон спрашивал бы
  // сопряжение каждый раз заново.
  BLESecurity *sec = new BLESecurity();
  sec->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND);
  sec->setCapability(ESP_IO_CAP_NONE);
  sec->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  sec->setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  sec->setKeySize(16);
  BLEDevice::setSecurityCallbacks(new HidSecurityCb());

  // Реклама: сервис 0x1812 + appearance "клавиатура". Явные данные нужны,
  // чтобы адаптер увидел HID ещё до подключения и показал его в списке
  // как клавиатуру, а не как непонятное BLE-устройство.
  BLEAdvertisementData advData;
  advData.setFlags(0x06);                          // LE General + BR/EDR not supported
  advData.setCompleteServices(BLEUUID((uint16_t)0x1812));
  advData.setAppearance(HID_KEYBOARD);
  BLEAdvertisementData scanData;
  scanData.setName("UBPD HID");

  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanData);
  adv->setMinInterval(0x20);
  adv->setMaxInterval(0x40);
  adv->setScanResponse(true);

  sReady = true;
  Serial.printf("[i] HID: готов, report map %u Б, реклама \"UBPD HID\"\n",
                (unsigned)sizeof(HID_REPORT_MAP));
  return true;
}

bool hidIsReady() { return sReady; }
bool hidConnected() { return sConnected; }
bool hidEncrypted() { return sEncrypted; }
uint16_t hidMtu() { return sMtu; }
const char *hidPeer() { return sPeer; }
bool hidAdvertising() { return sAdvOn; }

bool hidStartAdv() {
  if (!hidInit()) return false;
  sWantAdv = true;
  if (sAdvOn || sConnected) return true;
  BLEDevice::getAdvertising()->start();
  sAdvOn = true;
  Serial.println("[i] HID: реклама включена");
  return true;
}

void hidStopAdv() {
  sWantAdv = false;
  if (!sAdvOn) return;
  BLEDevice::getAdvertising()->stop();
  sAdvOn = false;
  Serial.println("[i] HID: реклама выключена");
}

void hidDisconnect() {
  if (!sConnected || !sServer) return;
  sServer->disconnect(sConnId);
  sConnected = false;
  sEncrypted = false;
}

// Нажатие с автоматическим отпусканием через HID_TAP_MS.
bool hidKey(uint8_t mod, uint8_t usage) {
  if (!sReady) return false;
  uint8_t k[1] = {usage};
  kbdSend((uint8_t)(sHeldMod | mod), k, usage ? 1 : 0);
  sRelKind = REL_KEY;
  sRelAt = millis() + HID_TAP_MS;
  return true;
}

bool hidKeyDown(uint8_t mod, uint8_t usage) {
  if (!sReady) return false;
  uint8_t k[1] = {usage};
  kbdSend((uint8_t)(mod | sHeldMod), k, usage ? 1 : 0);
  return true;
}

bool hidKeyUp() {
  if (!sReady) return false;
  sRelKind = REL_NONE;
  kbdRelease();
  return true;
}

bool hidCombo(uint8_t mod, const uint8_t *usages, uint8_t n) {
  if (!sReady) return false;
  kbdSend((uint8_t)(sHeldMod | mod), usages, n);
  sRelKind = REL_KEY;
  sRelAt = millis() + HID_TAP_MS;
  return true;
}

bool hidHold(uint8_t mod) {
  sHeldMod |= mod;
  return true;
}

bool hidMedia(uint16_t usage) {
  if (!sReady) return false;
  consumerSend(usage);
  sRelKind = REL_MEDIA;
  sRelAt = millis() + HID_MEDIA_MS;
  return true;
}

bool hidMouse(int8_t dx, int8_t dy, int8_t wheel) {
  if (!sReady) return false;
  mouseSend(sMouseBtn, dx, dy, wheel);
  if (dx || dy || wheel) {
    sRelKind = REL_MOUSE;
    sRelAt = millis() + HID_TAP_MS;
  }
  return true;
}

bool hidMouseClick(uint8_t buttons) {
  if (!sReady) return false;
  mouseSend((uint8_t)(sMouseBtn | buttons), 0, 0, 0);
  sRelKind = REL_MOUSE;
  sRelAt = millis() + HID_TAP_MS;
  return true;
}

void hidReleaseAll() {
  sRelKind = REL_NONE;
  sMouseBtn = 0;
  kbdRelease();
  mouseSend(0, 0, 0, 0);
  consumerSend(0);
}

// Поставить текст в очередь печати (UTF-8, кириллица транслитерируется).
void hidTypeAsync(const char *utf8) {
  hidTextTranslit(utf8, sAsync, sizeof(sAsync));
  sAsyncPos = 0;
  sAsyncOn = sAsync[0] != 0;
  sAsyncAt = millis();
}

bool hidTypeBusy() { return sAsyncOn; }

// Периодическая работа: отпускание клавиш, повтор рекламы, добивание шифрования.
void hidTick() {
  uint32_t now = millis();

  // Печать из очереди: символ раз в 20 мс, после перевода строки чуть дольше.
  if (sAsyncOn && (int32_t)(now - sAsyncAt) >= 0) {
    char c = sAsync[sAsyncPos];
    if (!c) {
      sAsyncOn = false;
    } else {
      uint8_t mod = 0, usage = 0;
      if (hidAsciiKey(c, &mod, &usage)) hidKey(mod, usage);
      sAsyncPos++;
      sAsyncAt = now + (c == '\n' ? 30 : 20);
      sAsyncOn = sAsync[sAsyncPos] != 0;
    }
  }

  if (sRelKind != REL_NONE && (int32_t)(now - sRelAt) >= 0) {
    uint8_t kind = sRelKind;
    sRelKind = REL_NONE;
    if (kind == REL_KEY) kbdRelease();
    else if (kind == REL_MEDIA) consumerSend(0);
    else if (kind == REL_MOUSE) mouseSend(sMouseBtn, 0, 0, 0);
  }

  // Сопряжение не началось само - просим шифрование ещё раз.
  if (sConnected && sEncWanted && !sEncrypted && now - sEncAt > HID_ENC_RETRY_MS) {
    sEncAt = now;
    esp_ble_set_encryption(sPeerBda, ESP_BLE_SEC_ENCRYPT);
  }

  // Хост отвалился, а экран всё ещё хочет рекламу - поднимаем её сами.
  if (sWantAdv && !sConnected && !sAdvOn && (int32_t)(now - sAdvAt) >= 0) {
    BLEDevice::getAdvertising()->start();
    sAdvOn = true;
  }
}
