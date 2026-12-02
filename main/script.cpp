#include "config.h"
#include <sys/stat.h>
#include <dirent.h>
#include <esp_spiffs.h>
#include <stdarg.h>
#include <string.h>

// ==================== СКРИПТЫ (API v1) ====================
// Сценарий - это текстовый файл в разделе spiffs, папка /spiffs/scripts.
// Прибор читает его построчно и выполняет команды: печатает текст как
// клавиатура, жмёт клавиши, двигает мышь, шлёт медиакоманды.
//
// Зачем: прибор должен уметь САМ что-то делать с чужим экраном - открыть
// заметки, напечатать сообщение, переключить трек. Скрипт - это макрос,
// который живёт на приборе и не требует ни телефона, ни ПК.
//
// Раздел spiffs лежит в partitions.csv и раньше не использовался: SD-карта на
// железе не поднимается (sdmmc_card_init 0x107), а для скриптов много места и
// не надо - 896 КБ с запасом.
//
// Формат: одна команда на строку, # - комментарий, регистр не важен.
//   text Привет!        - напечатать строку (кириллица транслитерируется)
//   key enter           - нажать и отпустить клавишу
//   combo ctrl shift esc- модификаторы + клавиша
//   hold ctrl           - зажать модификатор; release - отпустить всё
//   media play|next|prev|mute|volup|voldn|stop
//   mouse move 30 -10 | mouse click | mouse right | mouse wheel 2
//   delay 500           - пауза в мс (не блокирует прибор)
//   toast Текст         - показать сообщение на экране
//   repeat 3 ... end    - повторить блок
//   if hid ... end      - выполнить, только если есть подключение (if !hid)
//   def имя ... end     - объявить подпрограмму; call имя - вызвать
//   stop                - закончить сценарий

#define SCRIPT_MNT "/spiffs"
#define SCRIPT_DIR_FALLBACK SCRIPT_MNT "/scripts"
#define SCRIPT_DIR_SD "/sdcard/UBPD/scripts"
#define SCRIPT_MAX 16
#define SCRIPT_BUF 12000
#define SCRIPT_TEXT 192
#define SCRIPT_STEPS_MAX 4000
#define SCRIPT_TIME_MS 120000
#define SCRIPT_MARK_MAX 4
#define SCRIPT_DEF_MAX 6
#define SCRIPT_CALL_MAX 4
#define SCRIPT_NAME_LEN 32

// Поставь 1, чтобы каждая исполненная строка печаталась в serial (отладка).
#define SCRIPT_TRACE 0

static bool sFs = false;
static bool sSd = false;                    // сценарии читаем с карты?
static char sDir[48] = SCRIPT_DIR_FALLBACK; // текущая папка со сценариями
static char *sBuf = nullptr;
static size_t sPos = 0, sLen = 0;
static bool sRunning = false;
static uint32_t sWaitUntil = 0, sStartAt = 0;
static uint16_t sSteps = 0;
static uint16_t sLineNo = 0;
static char sName[SCRIPT_NAME_LEN] = "";
static char sStatus[SCREEN_W / 5 + 8] = "ГОТОВ";

// текст, который печатаем по одной букве
static char sText[SCRIPT_TEXT] = "";
static uint16_t sTextPos = 0;
static bool sTextActive = false;
static uint32_t sTextNext = 0;

struct Mark {
  size_t pos;
  uint16_t left;
};
static Mark sMarks[SCRIPT_MARK_MAX];
static uint8_t sMarkDepth = 0;

struct Def {
  char name[12];
  size_t pos;
};
static Def sDefs[SCRIPT_DEF_MAX];
static uint8_t sDefCount = 0;
static size_t sCallStack[SCRIPT_CALL_MAX];
static uint8_t sCallDepth = 0;

// ==================== ФАЙЛЫ ====================
static void setStatus(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(sStatus, sizeof(sStatus), fmt, ap);
  va_end(ap);
}

bool scriptFsOk() { return sFs; }

// Демо-файл создаём, только если его нет: свои сценарии не перетираем.
static void ensureDemo(const char *name, const char *body) {
  char path[80];
  snprintf(path, sizeof(path), "%s/%s", sDir, name);
  struct stat st;
  if (stat(path, &st) == 0) return;
  FILE *f = fopen(path, "w");
  if (!f) return;
  fputs(body, f);
  fclose(f);
  Serial.printf("[i] СКРИПТ: создан пример %s\n", name);
}

static const char *const DEMO_MAIN =
  "# Демо v0.6: печать текста и медиа\n"
  "# Открой блокнот на телефоне, запусти этот сценарий.\n"
  "text Hello from UBPD!\n"
  "key enter\n"
  "text Script API v1 works.\n"
  "key enter\n"
  "delay 300\n"
  "media mute\n"
  "delay 400\n"
  "media mute\n"
  "toast готово\n";

static const char *const DEMO_MOUSE =
  "# Демо мыши: курсор проходит квадрат\n"
  "repeat 4\n"
  "mouse move 60 0\n"
  "delay 150\n"
  "mouse move 0 40\n"
  "delay 150\n"
  "mouse move -60 0\n"
  "delay 150\n"
  "mouse move 0 -40\n"
  "delay 150\n"
  "end\n"
  "toast квадрат\n";

static const char *const DEMO_API =
  "# Все команды API v1 по порядку\n"
  "def hello\n"
  "  text hello\n"
  "  key enter\n"
  "end\n"
  "if hid\n"
  "  call hello\n"
  "end\n"
  "repeat 2\n"
  "  media next\n"
  "  delay 250\n"
  "end\n"
  "mouse move 30 30\n"
  "mouse click\n"
  "toast API OK\n";

bool scriptInit() {
  if (sBuf) return true;
  sBuf = (char *)malloc(SCRIPT_BUF);
  if (!sBuf) {
    setStatus("НЕТ ПАМЯТИ");
    return false;
  }
  sBuf[0] = 0;

  esp_vfs_spiffs_conf_t conf = {
    .base_path = SCRIPT_MNT,
    .partition_label = "spiffs",
    .max_files = 6,
    .format_if_mount_failed = true,
  };
  esp_err_t err = esp_vfs_spiffs_register(&conf);
  if (err != ESP_OK) {
    sFs = false;
    Serial.printf("[!] СКРИПТ: раздел spiffs не смонтирован (%s)\n", esp_err_to_name(err));
    setStatus("НЕТ РАЗДЕЛА");
    return false;
  }

  size_t total = 0, used = 0;
  esp_spiffs_info("spiffs", &total, &used);
  sFs = true;
  Serial.printf("[i] СКРИПТ: spiffs %u КБ, занято %u КБ\n",
                (unsigned)(total / 1024), (unsigned)(used / 1024));

  struct stat st;
  if (stat(SCRIPT_DIR_FALLBACK, &st) != 0) mkdir(SCRIPT_DIR_FALLBACK, 0777);

  // Карта приоритетнее внутреннего раздела: там место не кончается, а файлы
  // удобно класть с компьютера. Если карты нет - работаем с SPIFFS.
  if (sdMounted()) {
    struct stat sdSt;
    if (stat(SCRIPT_DIR_SD, &sdSt) != 0) mkdir(SCRIPT_DIR_SD, 0777);
    if (stat(SCRIPT_DIR_SD, &sdSt) == 0) {
      snprintf(sDir, sizeof(sDir), "%s", SCRIPT_DIR_SD);
      sSd = true;
    }
  }
  Serial.printf("[i] СКРИПТ: папка %s (%s)\n", sDir, sSd ? "карта" : "SPIFFS");

  // Примеры кладём по отдельности: отсутствующий файл создаём, существующий
  // (свой сценарий с тем же именем) не трогаем.
  ensureDemo("demo.txt", DEMO_MAIN);
  ensureDemo("demo-mouse.txt", DEMO_MOUSE);
  ensureDemo("demo-api.txt", DEMO_API);
  return true;
}

int16_t scriptCount() {
  if (!sFs) return 0;
  DIR *d = opendir(sDir);
  if (!d) return 0;
  int16_t n = 0;
  struct dirent *e;
  while ((e = readdir(d)) != nullptr) {
    if (e->d_name[0] == '.') continue;
    if (n >= SCRIPT_MAX) break;
    n++;
  }
  closedir(d);
  return n;
}

// Индекс -> имя файла без .txt. Порядок - как отдаёт opendir (по созданию),
// поэтому демо-файлы всегда вверху.
bool scriptAt(int16_t idx, char *out, size_t maxLen) {
  if (!sFs || idx < 0) return false;
  DIR *d = opendir(sDir);
  if (!d) return false;
  int16_t i = 0;
  bool found = false;
  struct dirent *e;
  while ((e = readdir(d)) != nullptr) {
    if (e->d_name[0] == '.') continue;
    if (i == idx) {
      snprintf(out, maxLen, "%s", e->d_name);
      found = true;
      break;
    }
    i++;
  }
  closedir(d);
  return found;
}

const char *scriptStatus() { return sStatus; }
const char *scriptNameCur() { return sName; }
uint16_t scriptLine() { return sLineNo; }
bool scriptRunning() { return sRunning; }

// ==================== ПАРСЕР СТРОК ====================
static const char *skipWs(const char *p) {
  while (*p == ' ' || *p == '\t') p++;
  return p;
}

// Команда в начале строки (регистр не важен), после неё пробел или конец.
static bool isCmd(const char *line, const char *cmd) {
  const char *p = skipWs(line);
  size_t n = strlen(cmd);
  if (strncasecmp(p, cmd, n) != 0) return false;
  return p[n] == 0 || p[n] == ' ' || p[n] == '\t';
}

static const char *cmdArgs(const char *line, const char *cmd) {
  const char *p = skipWs(line);
  return skipWs(p + strlen(cmd));
}

// Строка читается в отдельный буфер: раньше мы писали нуль прямо в файл на
// месте '\n', а для repeat/end сценарий возвращается назад по тем же байтам -
// и упирался в уже забитый нуль, крутясь на месте. Теперь исходник не трогаем.
static char nextBuf[200];

static char *nextLine() {
  if (sPos >= sLen) return nullptr;
  const char *p = sBuf + sPos;
  const char *nl = (const char *)memchr(p, '\n', sLen - sPos);
  size_t n = nl ? (size_t)(nl - p) : (sLen - sPos);
  sPos += n + (nl ? 1 : 0);
  sLineNo++;
  if (n && p[n - 1] == '\r') n--;
  if (n >= sizeof(nextBuf)) n = sizeof(nextBuf) - 1;
  memcpy(nextBuf, p, n);
  nextBuf[n] = 0;
  return nextBuf;
}

// Пропустить блок до парного end (глубина считается по if/repeat/def).
static void skipBlock() {
  int depth = 1;
  while (const char *line = nextLine()) {
    if (isCmd(line, "if") || isCmd(line, "repeat") || isCmd(line, "def")) depth++;
    else if (isCmd(line, "end")) {
      if (--depth == 0) return;
    }
  }
}

// ==================== ТЕКСТ ====================
// Строка может содержать \n и \t: \n печатает Enter, \t - Tab.
static void prepareText(const char *src) {
  char raw[SCRIPT_TEXT * 2];
  size_t o = 0;
  for (const char *p = src; *p && o + 1 < sizeof(raw); p++) {
    if (p[0] == '\\' && p[1]) {
      p++;
      if (*p == 'n') raw[o++] = '\n';
      else if (*p == 't') raw[o++] = '\t';
      else raw[o++] = *p;
    } else {
      raw[o++] = *p;
    }
  }
  raw[o] = 0;
  // Кавычки по краям - для красоты в скрипте, в текст не попадают.
  const char *s = raw;
  size_t n = strlen(s);
  if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
    s++;
    n -= 2;
  }
  char trimmed[SCRIPT_TEXT];
  size_t k = n < sizeof(trimmed) - 1 ? n : sizeof(trimmed) - 1;
  memcpy(trimmed, s, k);
  trimmed[k] = 0;
  hidTextTranslit(trimmed, sText, sizeof(sText));
  sTextPos = 0;
  sTextActive = sText[0] != 0;
  sTextNext = millis();
}

// ==================== ВЫПОЛНЕНИЕ ====================
static void finish(const char *why) {
  sRunning = false;
  sTextActive = false;
  sMarkDepth = 0;
  sCallDepth = 0;
  hidReleaseAll();
  setStatus("%s", why);
  Serial.printf("[i] СКРИПТ %s: %s (шагов %u)\n", sName, why, (unsigned)sSteps);
}

void scriptStop() {
  if (!sRunning) {
    setStatus("ГОТОВ");
    return;
  }
  finish("ОСТАНОВЛЕН");
}

bool scriptStartByName(const char *name) {
  if (sRunning) scriptStop();
  if (!scriptInit() || !sFs) {
    setStatus("НЕТ РАЗДЕЛА");
    return false;
  }
  if (!hidInit()) {
    setStatus("HID НЕ ГОТОВ");
    return false;
  }

  char path[96];
  snprintf(path, sizeof(path), "%s/%s", sDir, name);
  FILE *f = fopen(path, "r");
  if (!f) {
    setStatus("НЕТ ФАЙЛА");
    return false;
  }
  size_t n = fread(sBuf, 1, SCRIPT_BUF - 1, f);
  fclose(f);
  if (n >= SCRIPT_BUF - 1) {
    setStatus("ФАЙЛ ВЕЛИК");
    return false;
  }
  sBuf[n] = 0;
  sLen = n;
  sPos = 0;
  sLineNo = 0;
  sSteps = 0;
  sMarkDepth = 0;
  sDefCount = 0;
  sCallDepth = 0;
  sTextActive = false;
  sWaitUntil = millis();
  sStartAt = millis();
  sRunning = true;
  snprintf(sName, sizeof(sName), "%s", name);
  setStatus("ИДЁТ");
  Serial.printf("[i] СКРИПТ: старт %s (%u Б)\n", name, (unsigned)n);
  return true;
}

static uint16_t argInt(const char *p) {
  while (*p == ' ') p++;
  int v = atoi(p);
  if (v < 0) v = 0;
  return (uint16_t)v;
}

static void mediaByName(const char *n, bool *ok) {
  *ok = true;
  if (!strcasecmp(n, "play") || !strcasecmp(n, "playpause")) hidMedia(0x00CD);
  else if (!strcasecmp(n, "next")) hidMedia(0x00B5);
  else if (!strcasecmp(n, "prev") || !strcasecmp(n, "previous")) hidMedia(0x00B6);
  else if (!strcasecmp(n, "stop")) hidMedia(0x00B7);
  else if (!strcasecmp(n, "mute")) hidMedia(0x00E2);
  else if (!strcasecmp(n, "volup")) hidMedia(0x00E9);
  else if (!strcasecmp(n, "voldn")) hidMedia(0x00EA);
  else *ok = false;
}

// Одна строка сценария. Возвращает false, если сценарий закончился.
static bool execLine(const char *line) {
  const char *p = skipWs(line);
  if (*p == 0 || *p == '#') return true;

  if (isCmd(p, "text")) {
    prepareText(cmdArgs(p, "text"));
    sWaitUntil = millis();
    return true;
  }

  if (isCmd(p, "delay")) {
    sWaitUntil = millis() + argInt(cmdArgs(p, "delay"));
    return true;
  }

  if (isCmd(p, "key")) {
    const char *a = cmdArgs(p, "key");
    char name[16];
    size_t k = 0;
    while (a[k] && a[k] != ' ' && k < sizeof(name) - 1) { name[k] = a[k]; k++; }
    name[k] = 0;
    uint8_t usage = hidKeyByName(name);
    if (usage == 0xFF) {
      setStatus("НЕ ЗНАЮ КЛАВИШУ");
      Serial.printf("[!] СКРИПТ: неизвестная клавиша \"%s\"\n", name);
    } else {
      hidKey(0, usage);
    }
    sWaitUntil = millis() + 20;
    return true;
  }

  if (isCmd(p, "combo")) {
    // combo ctrl shift esc: все токены кроме последнего - модификаторы
    char toks[4][16];
    uint8_t ntok = 0;
    const char *a = cmdArgs(p, "combo");
    while (*a && ntok < 4) {
      while (*a == ' ') a++;
      if (!*a) break;
      size_t k = 0;
      while (*a && *a != ' ' && k < sizeof(toks[0]) - 1) toks[ntok][k++] = *a++;
      toks[ntok][k] = 0;
      ntok++;
    }
    if (ntok < 2) {
      setStatus("COMBO: МАЛО");
    } else {
      uint8_t mod = 0;
      for (uint8_t i = 0; i + 1 < ntok; i++) mod |= modBit(toks[i]);
      uint8_t usage = hidKeyByName(toks[ntok - 1]);
      if (usage == 0xFF) setStatus("НЕ ЗНАЮ КЛАВИШУ");
      else hidCombo(mod, &usage, 1);
    }
    sWaitUntil = millis() + 20;
    return true;
  }

  if (isCmd(p, "hold")) {
    uint8_t m = modBit(cmdArgs(p, "hold"));
    if (m) hidHold(m);
    else setStatus("НЕ ЗНАЮ МОДИФ.");
    sWaitUntil = millis() + 10;
    return true;
  }

  if (isCmd(p, "release")) {
    hidReleaseAll();
    sWaitUntil = millis() + 10;
    return true;
  }

  if (isCmd(p, "media")) {
    bool ok = false;
    mediaByName(cmdArgs(p, "media"), &ok);
    if (!ok) setStatus("НЕ ЗНАЮ MEDIA");
    sWaitUntil = millis() + 20;
    return true;
  }

  if (isCmd(p, "mouse")) {
    const char *a = cmdArgs(p, "mouse");
    if (isCmd(a, "move")) {
      int dx = 0, dy = 0;
      sscanf(cmdArgs(a, "move"), "%d %d", &dx, &dy);
      if (dx > 127) dx = 127;
      if (dx < -127) dx = -127;
      if (dy > 127) dy = 127;
      if (dy < -127) dy = -127;
      hidMouse((int8_t)dx, (int8_t)dy, 0);
      // Большие перемещения режем на куски - за один отчёт больше 127 нельзя.
      sWaitUntil = millis() + 20;
    } else if (isCmd(a, "click")) {
      hidMouseClick(0x01);
      sWaitUntil = millis() + 30;
    } else if (isCmd(a, "right")) {
      hidMouseClick(0x02);
      sWaitUntil = millis() + 30;
    } else if (isCmd(a, "wheel")) {
      int w = atoi(cmdArgs(a, "wheel"));
      if (w > 127) w = 127;
      if (w < -127) w = -127;
      hidMouse(0, 0, (int8_t)w);
      sWaitUntil = millis() + 30;
    } else {
      setStatus("MOUSE: ЧТО?");
    }
    return true;
  }

  if (isCmd(p, "toast")) {
    toast(cmdArgs(p, "toast"), 2000);
    sWaitUntil = millis() + 10;
    return true;
  }

  if (isCmd(p, "repeat")) {
    uint16_t n = argInt(cmdArgs(p, "repeat"));
    if (n == 0) {
      skipBlock();
    } else if (sMarkDepth < SCRIPT_MARK_MAX) {
      sMarks[sMarkDepth].pos = sPos;
      sMarks[sMarkDepth].left = n;
      sMarkDepth++;
    }
    return true;
  }

  if (isCmd(p, "end")) {
    if (sMarkDepth) {
      Mark &m = sMarks[sMarkDepth - 1];
      if (--m.left == 0) sMarkDepth--;
      else sPos = m.pos;
    }
    return true;
  }

  if (isCmd(p, "if")) {
    const char *c = cmdArgs(p, "if");
    bool yes = true;
    if (isCmd(c, "hid") || isCmd(c, "connected")) yes = hidConnected();
    else if (isCmd(c, "nohid") || isCmd(c, "!hid")) yes = !hidConnected();
    if (!yes) skipBlock();
    return true;
  }

  if (isCmd(p, "def")) {
    char name[12];
    snprintf(name, sizeof(name), "%s", cmdArgs(p, "def"));
    if (sDefCount < SCRIPT_DEF_MAX) {
      snprintf(sDefs[sDefCount].name, sizeof(sDefs[sDefCount].name), "%s", name);
      sDefs[sDefCount].pos = sPos;
      sDefCount++;
    }
    skipBlock();
    return true;
  }

  if (isCmd(p, "call")) {
    char name[12];
    snprintf(name, sizeof(name), "%s", cmdArgs(p, "call"));
    int16_t found = -1;
    for (uint8_t i = 0; i < sDefCount; i++) {
      if (!strcmp(sDefs[i].name, name)) { found = i; break; }
    }
    if (found < 0) {
      setStatus("НЕТ DEF %s", name);
    } else if (sCallDepth >= SCRIPT_CALL_MAX) {
      setStatus("СЛИШКОМ ГЛУБОКО");
    } else {
      sCallStack[sCallDepth++] = sPos;
      sPos = sDefs[found].pos;
    }
    return true;
  }

  if (isCmd(p, "stop")) {
    finish("ГОТОВО");
    return false;
  }

  setStatus("НЕ ЗНАЮ: %s", p);
  Serial.printf("[!] СКРИПТ: неизвестная команда \"%s\"\n", p);
  return true;
}

void scriptTick() {
  if (!sRunning) return;
  uint32_t now = millis();

  // Печать текста: по одной букве, чтобы хост успевал всё разобрать.
  if (sTextActive) {
    if ((int32_t)(now - sTextNext) < 0) return;
    if (sText[sTextPos] == 0) {
      sTextActive = false;
      sWaitUntil = now + 10;
      return;
    }
    char c = sText[sTextPos++];
    uint8_t mod = 0, usage = 0;
    if (hidAsciiKey(c, &mod, &usage)) hidKey(mod, usage);
    sWaitUntil = now + (c == '\n' ? 30 : 14);
    sTextNext = sWaitUntil;
    return;
  }

  if ((int32_t)(now - sWaitUntil) < 0) return;

  if (now - sStartAt > SCRIPT_TIME_MS) { finish("СТОП: ТАЙМАУТ"); return; }
  if (++sSteps > SCRIPT_STEPS_MAX) { finish("СТОП: ЛИМИТ"); return; }

  const char *line = nextLine();
  if (!line) {
    if (sCallDepth) {
      sPos = sCallStack[--sCallDepth];
      return;
    }
    finish("ГОТОВО");
    return;
  }
#if SCRIPT_TRACE
  Serial.printf("[T] %u: %s\n", (unsigned)sLineNo, line);
#endif
  execLine(line);
}