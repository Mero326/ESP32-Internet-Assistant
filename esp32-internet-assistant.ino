#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <Wire.h>
#include <U8g2lib.h>

/*
  ESP32 Dev Kit v1 + SH1106 128x64 OLED + 6 buttons

  Wiring:
  OLED VCC -> 3V3
  OLED GND -> GND
  OLED SCL -> GPIO 22
  OLED SDA -> GPIO 21

  UP    -> GPIO 13
  DOWN  -> GPIO 12
  LEFT  -> GPIO 14
  RIGHT -> GPIO 27
  OK    -> GPIO 26
  BACK  -> GPIO 25

  Libraries required from Arduino Library Manager:
  - U8g2

  Notes:
  - Real LLM chat without an external AI service/API is not possible on ESP32.
  - The "AI chat" screen below is implemented as a no-key internet assistant:
    it checks connectivity, accepts EN/RU input, and tries to fetch a concise
    answer from open web sources without API keys.
*/

// ------------------------------ Hardware ------------------------------

static const uint8_t PIN_BTN_UP = 13;
static const uint8_t PIN_BTN_DOWN = 12;
static const uint8_t PIN_BTN_LEFT = 14;
static const uint8_t PIN_BTN_RIGHT = 27;
static const uint8_t PIN_BTN_OK = 26;
static const uint8_t PIN_BTN_BACK = 25;

static const uint8_t I2C_SDA_PIN = 21;
static const uint8_t I2C_SCL_PIN = 22;

static const uint16_t SCREEN_WIDTH = 128;
static const uint16_t SCREEN_HEIGHT = 64;
static const uint8_t TEXT_BASELINE_STEP = 8;
static const uint8_t TEXT_FIRST_BASELINE = 7;
static const uint8_t TEXT_LINES_TOTAL = 8;

static const uint8_t WIFI_LIST_VISIBLE = 7;
static const uint8_t RESPONSE_LINES_PER_PAGE = 7;
static const uint8_t KEYBOARD_ROWS = 5;
static const uint8_t COMMAND_COUNT = 6;
static const uint16_t MAX_INPUT_CHARS = 100;
static const uint16_t MAX_RESPONSE_CHARS = 1800;
static const uint8_t MAX_WIFI_NETWORKS = 20;
static const uint8_t MAX_WRAPPED_LINES = 96;

static const uint16_t BTN_DEBOUNCE_MS = 30;
static const uint16_t BTN_LONG_PRESS_MS = 550;
static const uint16_t BTN_REPEAT_START_MS = 420;
static const uint16_t BTN_REPEAT_MS = 135;

// ------------------------------ Display ------------------------------

U8G2_SH1106_128X64_NONAME_F_HW_I2C display(U8G2_R0, U8X8_PIN_NONE);
Preferences prefs;

// ------------------------------ App state ------------------------------

enum ScreenState {
  SCREEN_SPLASH,
  SCREEN_MAIN_MENU,
  SCREEN_WIFI_LIST,
  SCREEN_KEYBOARD,
  SCREEN_BUSY,
  SCREEN_RESPONSE,
  SCREEN_MESSAGE
};

enum ButtonId {
  BTN_UP = 0,
  BTN_DOWN,
  BTN_LEFT,
  BTN_RIGHT,
  BTN_OK,
  BTN_BACK,
  BTN_COUNT
};

enum KeyboardMode {
  KB_MODE_WIFI_PASSWORD,
  KB_MODE_CHAT
};

enum KeyboardLanguage {
  KB_LANG_EN,
  KB_LANG_RU
};

enum KeyboardLayer {
  KB_LAYER_MAIN,
  KB_LAYER_SYMBOLS
};

enum ShiftMode {
  SHIFT_LOWER,
  SHIFT_ONCE,
  SHIFT_LOCK
};

struct ButtonState {
  uint8_t pin;
  bool rawDown;
  bool stableDown;
  bool clickEvent;
  bool longEvent;
  bool repeatEvent;
  bool longFired;
  unsigned long lastRawChangeMs;
  unsigned long pressedMs;
  unsigned long nextRepeatMs;
};

struct WifiEntry {
  String ssid;
  int32_t rssi;
  wifi_auth_mode_t authMode;
};

struct KeyboardContext {
  KeyboardMode mode;
  KeyboardLanguage language;
  KeyboardLayer layer;
  ShiftMode shift;
  ScreenState returnScreen;
  String title;
  String value;
  String wifiSsid;
  uint16_t maxChars;
  int row;
  int col;
};

struct MessageContext {
  String title;
  String body;
  ScreenState returnScreen;
  unsigned long autoCloseAt;
};

ScreenState currentScreen = SCREEN_SPLASH;
ScreenState screenBeforeBusy = SCREEN_MAIN_MENU;

ButtonState buttons[BTN_COUNT];
WifiEntry wifiEntries[MAX_WIFI_NETWORKS];
int wifiCount = 0;
int wifiCursor = 0;
int wifiScroll = 0;
int mainMenuIndex = 0;

KeyboardContext keyboard;
MessageContext messageBox;

String responseText;
String responseLines[MAX_WRAPPED_LINES];
int responseLineCount = 0;
int responsePage = 0;
int responsePages = 1;

String busyTitle;
String busyLine1;
String busyLine2;

String savedSsid;
String savedPassword;
String lastChatLanguage = "RU";

bool internetProbeValid = false;
bool internetAvailable = false;
unsigned long lastInternetProbeMs = 0;

// ------------------------------ Keyboard layouts ------------------------------

const char *EN_MAIN_LOWER[KEYBOARD_ROWS] = {
  "1234567890",
  "qwertyuiop",
  "asdfghjkl",
  "zxcvbnm.,?",
  "!@#_-+=/"
};

const char *EN_MAIN_UPPER[KEYBOARD_ROWS] = {
  "1234567890",
  "QWERTYUIOP",
  "ASDFGHJKL",
  "ZXCVBNM.,?",
  "!@#_-+=/"
};

const char *RU_MAIN_LOWER[KEYBOARD_ROWS] = {
  "1234567890",
  "йцукенгшщз",
  "хъфывапрол",
  "джэячсмить",
  "бюё.,?!"
};

const char *RU_MAIN_UPPER[KEYBOARD_ROWS] = {
  "1234567890",
  "ЙЦУКЕНГШЩЗ",
  "ХЪФЫВАПРОЛ",
  "ДЖЭЯЧСМИТЬ",
  "БЮЁ.,?!"
};

const char *SYMBOL_ROWS[KEYBOARD_ROWS] = {
  "1234567890",
  "!\"#$%&'()*",
  "+,-./:;=?@",
  "[]{}<>\\|~^",
  "_`()      "
};

// ------------------------------ Utility ------------------------------

static int lineY(int lineIndex) {
  return TEXT_FIRST_BASELINE + (lineIndex * TEXT_BASELINE_STEP);
}

static size_t utf8CharSize(uint8_t c) {
  if ((c & 0x80) == 0x00) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

static int utf8Length(const String &s) {
  int count = 0;
  for (size_t i = 0; i < (size_t)s.length();) {
    i += utf8CharSize((uint8_t)s[i]);
    count++;
  }
  return count;
}

static String utf8CharAt(const String &s, int index) {
  int count = 0;
  for (size_t i = 0; i < (size_t)s.length();) {
    size_t size = utf8CharSize((uint8_t)s[i]);
    if (count == index) {
      return s.substring(i, i + size);
    }
    i += size;
    count++;
  }
  return "";
}

static String utf8RemoveLastChar(const String &s) {
  if (s.isEmpty()) {
    return s;
  }
  int i = s.length() - 1;
  while (i > 0 && ((uint8_t)s[i] & 0xC0) == 0x80) {
    i--;
  }
  return s.substring(0, i);
}

static String utf8Tail(const String &s, int maxChars) {
  int total = utf8Length(s);
  if (total <= maxChars) {
    return s;
  }
  int toSkip = total - maxChars;
  int skipped = 0;
  int pos = 0;
  while (pos < s.length() && skipped < toSkip) {
    pos += utf8CharSize((uint8_t)s[pos]);
    skipped++;
  }
  return s.substring(pos);
}

static String utf8Head(const String &s, int maxChars) {
  if (utf8Length(s) <= maxChars) {
    return s;
  }
  int taken = 0;
  int pos = 0;
  while (pos < s.length() && taken < maxChars) {
    pos += utf8CharSize((uint8_t)s[pos]);
    taken++;
  }
  return s.substring(0, pos);
}

static uint32_t decodeUtf8Codepoint(const String &s, int &index) {
  uint8_t c = (uint8_t)s[index];
  if ((c & 0x80) == 0x00) {
    index += 1;
    return c;
  }
  if ((c & 0xE0) == 0xC0 && index + 1 < s.length()) {
    uint32_t value = ((uint32_t)(c & 0x1F) << 6) | ((uint8_t)s[index + 1] & 0x3F);
    index += 2;
    return value;
  }
  if ((c & 0xF0) == 0xE0 && index + 2 < s.length()) {
    uint32_t value = ((uint32_t)(c & 0x0F) << 12) |
                     (((uint8_t)s[index + 1] & 0x3F) << 6) |
                     ((uint8_t)s[index + 2] & 0x3F);
    index += 3;
    return value;
  }
  if ((c & 0xF8) == 0xF0 && index + 3 < s.length()) {
    uint32_t value = ((uint32_t)(c & 0x07) << 18) |
                     (((uint8_t)s[index + 1] & 0x3F) << 12) |
                     (((uint8_t)s[index + 2] & 0x3F) << 6) |
                     ((uint8_t)s[index + 3] & 0x3F);
    index += 4;
    return value;
  }
  index += 1;
  return c;
}

static bool containsCyrillic(const String &s) {
  int i = 0;
  while (i < s.length()) {
    uint32_t cp = decodeUtf8Codepoint(s, i);
    if ((cp >= 0x0400 && cp <= 0x052F) || cp == 0x2116) {
      return true;
    }
  }
  return false;
}

static void appendUtf8Codepoint(String &out, uint32_t cp) {
  if (cp <= 0x7F) {
    out += (char)cp;
  } else if (cp <= 0x7FF) {
    out += (char)(0xC0 | ((cp >> 6) & 0x1F));
    out += (char)(0x80 | (cp & 0x3F));
  } else if (cp <= 0xFFFF) {
    out += (char)(0xE0 | ((cp >> 12) & 0x0F));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xF0 | ((cp >> 18) & 0x07));
    out += (char)(0x80 | ((cp >> 12) & 0x3F));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}

static int hexToInt(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return 0;
}

static String parseJsonQuotedString(const String &json, int &pos) {
  if (pos >= json.length() || json[pos] != '"') {
    return "";
  }
  pos++;
  String out;
  while (pos < json.length()) {
    char c = json[pos++];
    if (c == '"') {
      break;
    }
    if (c == '\\' && pos < json.length()) {
      char esc = json[pos++];
      switch (esc) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          if (pos + 3 < json.length()) {
            uint32_t cp = 0;
            for (int i = 0; i < 4; i++) {
              cp = (cp << 4) | hexToInt(json[pos++]);
            }
            appendUtf8Codepoint(out, cp);
          }
          break;
        }
        default:
          out += esc;
          break;
      }
    } else {
      out += c;
    }
  }
  return out;
}

static String jsonGetString(const String &json, const String &key) {
  String needle = "\"" + key + "\"";
  int pos = json.indexOf(needle);
  if (pos < 0) {
    return "";
  }
  pos = json.indexOf(':', pos + needle.length());
  if (pos < 0) {
    return "";
  }
  pos++;
  while (pos < json.length() && isspace((unsigned char)json[pos])) {
    pos++;
  }
  if (pos >= json.length() || json[pos] != '"') {
    return "";
  }
  return parseJsonQuotedString(json, pos);
}

static String extractFirstOpenSearchTitle(const String &json) {
  int pos = json.indexOf('[');
  if (pos < 0) {
    return "";
  }
  pos = json.indexOf('[', pos + 1);
  if (pos < 0) {
    return "";
  }
  pos++;
  while (pos < json.length() && isspace((unsigned char)json[pos])) {
    pos++;
  }
  if (pos >= json.length() || json[pos] != '"') {
    return "";
  }
  return parseJsonQuotedString(json, pos);
}

static String urlEncode(const String &input) {
  static const char URL_HEX[] = "0123456789ABCDEF";
  String out;
  for (size_t i = 0; i < (size_t)input.length(); i++) {
    uint8_t c = (uint8_t)input[i];
    if ((c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += URL_HEX[(c >> 4) & 0x0F];
      out += URL_HEX[c & 0x0F];
    }
  }
  return out;
}

static String trimCopy(String s) {
  s.trim();
  return s;
}

static String normalizeSpaces(const String &input) {
  String out;
  bool lastWasSpace = false;
  for (size_t i = 0; i < (size_t)input.length(); i++) {
    char c = input[i];
    bool isSpace = (c == ' ' || c == '\n' || c == '\r' || c == '\t');
    if (isSpace) {
      if (!lastWasSpace) {
        out += ' ';
      }
      lastWasSpace = true;
    } else {
      out += c;
      lastWasSpace = false;
    }
  }
  out.trim();
  return out;
}

static String fitTextToWidth(const String &text, int maxWidth, bool keepTail = false) {
  if (display.getUTF8Width(text.c_str()) <= maxWidth) {
    return text;
  }

  String work = text;
  while (!work.isEmpty() && display.getUTF8Width(work.c_str()) > maxWidth) {
    if (keepTail) {
      int firstSize = utf8CharSize((uint8_t)work[0]);
      work = work.substring(firstSize);
    } else {
      work = utf8RemoveLastChar(work);
    }
  }
  return work;
}

static int clampInt(int value, int minValue, int maxValue) {
  if (value < minValue) return minValue;
  if (value > maxValue) return maxValue;
  return value;
}

static uint8_t detectOledAddress() {
  const uint8_t addresses[] = {0x3C, 0x3D};
  for (uint8_t i = 0; i < 2; i++) {
    Wire.beginTransmission(addresses[i]);
    if (Wire.endTransmission() == 0) {
      return addresses[i];
    }
  }
  return 0x3C;
}

static void clearWrappedLines() {
  for (int i = 0; i < MAX_WRAPPED_LINES; i++) {
    responseLines[i] = "";
  }
  responseLineCount = 0;
}

// ------------------------------ Buttons ------------------------------

static void initButtons() {
  const uint8_t pins[BTN_COUNT] = {
    PIN_BTN_UP, PIN_BTN_DOWN, PIN_BTN_LEFT, PIN_BTN_RIGHT, PIN_BTN_OK, PIN_BTN_BACK
  };

  for (int i = 0; i < BTN_COUNT; i++) {
    pinMode(pins[i], INPUT_PULLUP);
    buttons[i].pin = pins[i];
    buttons[i].rawDown = false;
    buttons[i].stableDown = false;
    buttons[i].clickEvent = false;
    buttons[i].longEvent = false;
    buttons[i].repeatEvent = false;
    buttons[i].longFired = false;
    buttons[i].lastRawChangeMs = 0;
    buttons[i].pressedMs = 0;
    buttons[i].nextRepeatMs = 0;
  }
}

static void updateButtons() {
  unsigned long now = millis();

  for (int i = 0; i < BTN_COUNT; i++) {
    ButtonState &btn = buttons[i];
    btn.clickEvent = false;
    btn.longEvent = false;
    btn.repeatEvent = false;

    bool rawNow = (digitalRead(btn.pin) == LOW);
    if (rawNow != btn.rawDown) {
      btn.rawDown = rawNow;
      btn.lastRawChangeMs = now;
    }

    if ((now - btn.lastRawChangeMs) >= BTN_DEBOUNCE_MS && btn.stableDown != btn.rawDown) {
      btn.stableDown = btn.rawDown;

      if (btn.stableDown) {
        btn.pressedMs = now;
        btn.nextRepeatMs = now + BTN_REPEAT_START_MS;
        btn.longFired = false;
      } else {
        if (!btn.longFired) {
          btn.clickEvent = true;
        }
      }
    }

    if (btn.stableDown) {
      if (!btn.longFired && (now - btn.pressedMs) >= BTN_LONG_PRESS_MS) {
        btn.longFired = true;
        btn.longEvent = true;
        btn.nextRepeatMs = now + BTN_REPEAT_MS;
      } else if (btn.longFired && now >= btn.nextRepeatMs &&
                 i != BTN_OK && i != BTN_BACK) {
        btn.repeatEvent = true;
        btn.nextRepeatMs = now + BTN_REPEAT_MS;
      }
    }
  }
}

static bool takeClick(ButtonId id) {
  bool value = buttons[id].clickEvent;
  buttons[id].clickEvent = false;
  return value;
}

static bool takeLong(ButtonId id) {
  bool value = buttons[id].longEvent;
  buttons[id].longEvent = false;
  return value;
}

static bool takePressOrRepeat(ButtonId id) {
  bool value = buttons[id].clickEvent || buttons[id].repeatEvent;
  buttons[id].clickEvent = false;
  buttons[id].repeatEvent = false;
  return value;
}

// ------------------------------ Drawing helpers ------------------------------

static void drawLeftRight(const String &left, const String &right, int baselineY) {
  String rightText = fitTextToWidth(right, SCREEN_WIDTH / 2);
  int rightW = display.getUTF8Width(rightText.c_str());
  String leftText = fitTextToWidth(left, SCREEN_WIDTH - rightW - 4);
  display.drawUTF8(0, baselineY, leftText.c_str());
  display.drawUTF8(SCREEN_WIDTH - rightW, baselineY, rightText.c_str());
}

static void drawCentered(const String &text, int baselineY) {
  String fit = fitTextToWidth(text, SCREEN_WIDTH - 2);
  int w = display.getUTF8Width(fit.c_str());
  int x = (SCREEN_WIDTH - w) / 2;
  display.drawUTF8(x, baselineY, fit.c_str());
}

static void drawSelectedTextLine(const String &text, int topY, int height) {
  display.drawBox(0, topY, SCREEN_WIDTH, height);
  display.setDrawColor(0);
  drawCentered(text, topY + 7);
  display.setDrawColor(1);
}

static void drawMessageBody(const String &body, int startLine, int maxLines) {
  clearWrappedLines();
  String work = body;
  work.replace("\r", "");

  String paragraph = "";
  for (int i = 0; i <= work.length(); i++) {
    bool end = (i == work.length());
    char c = end ? '\n' : work[i];
    if (c == '\n') {
      String trimmed = trimCopy(paragraph);
      if (trimmed.isEmpty()) {
        if (responseLineCount < MAX_WRAPPED_LINES) {
          responseLines[responseLineCount++] = "";
        }
      } else {
        String currentLine = "";
        String currentWord = "";

        for (int j = 0; j <= paragraph.length(); j++) {
          bool wordEnd = (j == paragraph.length()) || paragraph[j] == ' ';
          if (!wordEnd) {
            currentWord += paragraph[j];
          } else {
            if (!currentWord.isEmpty()) {
              String candidate = currentLine.isEmpty() ? currentWord : currentLine + " " + currentWord;
              if (display.getUTF8Width(candidate.c_str()) <= SCREEN_WIDTH - 2) {
                currentLine = candidate;
              } else {
                if (!currentLine.isEmpty() && responseLineCount < MAX_WRAPPED_LINES) {
                  responseLines[responseLineCount++] = currentLine;
                }
                if (display.getUTF8Width(currentWord.c_str()) <= SCREEN_WIDTH - 2) {
                  currentLine = currentWord;
                } else {
                  String part = "";
                  int charCount = utf8Length(currentWord);
                  for (int k = 0; k < charCount; k++) {
                    String ch = utf8CharAt(currentWord, k);
                    String partCandidate = part + ch;
                    if (display.getUTF8Width(partCandidate.c_str()) <= SCREEN_WIDTH - 2 || part.isEmpty()) {
                      part = partCandidate;
                    } else {
                      if (responseLineCount < MAX_WRAPPED_LINES) {
                        responseLines[responseLineCount++] = part;
                      }
                      part = ch;
                    }
                  }
                  currentLine = part;
                }
              }
              currentWord = "";
            }
          }
        }
        if (!currentLine.isEmpty() && responseLineCount < MAX_WRAPPED_LINES) {
          responseLines[responseLineCount++] = currentLine;
        }
      }
      paragraph = "";
    } else {
      paragraph += c;
    }
  }

  for (int i = 0; i < maxLines; i++) {
    int index = startLine + i;
    if (index >= responseLineCount) {
      break;
    }
    display.drawUTF8(0, lineY(i + 1), responseLines[index].c_str());
  }
}

// ------------------------------ HTTP and internet helpers ------------------------------

static bool httpGetText(const String &url, String &body, int timeoutMs = 9000) {
  body = "";
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(timeoutMs / 1000);

  HTTPClient http;
  http.useHTTP10(true);
  http.setConnectTimeout(timeoutMs);
  http.setTimeout(timeoutMs);
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);

  if (!http.begin(client, url)) {
    return false;
  }

  http.addHeader("User-Agent", "ESP32-OLED-Assistant/1.0");
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    body = http.getString();
    http.end();
    return true;
  }
  http.end();
  return false;
}

static bool probeInternetNow() {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClient client;
  HTTPClient http;
  http.useHTTP10(true);
  http.setConnectTimeout(3000);
  http.setTimeout(3000);

  if (!http.begin(client, "http://example.com/")) {
    return false;
  }

  int code = http.GET();
  http.end();
  return (code > 0);
}

static bool internetIsAvailable(bool forceRefresh = false) {
  unsigned long now = millis();
  if (!forceRefresh && internetProbeValid && (now - lastInternetProbeMs) < 10000UL) {
    return internetAvailable;
  }
  internetAvailable = probeInternetNow();
  internetProbeValid = true;
  lastInternetProbeMs = now;
  return internetAvailable;
}

// ------------------------------ Math parser ------------------------------

struct ExpressionParser {
  const char *ptr;
  bool ok;
  const char *errorPos;

  static void skipSpaces(const char *&p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
      p++;
    }
  }

  double parseNumber() {
    skipSpaces(ptr);
    char *endPtr = nullptr;
    double value = strtod(ptr, &endPtr);
    if (endPtr == ptr) {
      ok = false;
      errorPos = ptr;
      return 0.0;
    }
    ptr = endPtr;
    return value;
  }

  double parseFactor() {
    skipSpaces(ptr);
    if (*ptr == '+') {
      ptr++;
      return parseFactor();
    }
    if (*ptr == '-') {
      ptr++;
      return -parseFactor();
    }
    if (*ptr == '(') {
      ptr++;
      double value = parseExpression();
      skipSpaces(ptr);
      if (*ptr != ')') {
        ok = false;
        errorPos = ptr;
        return 0.0;
      }
      ptr++;
      return value;
    }
    return parseNumber();
  }

  double parseTerm() {
    double value = parseFactor();
    while (ok) {
      skipSpaces(ptr);
      if (*ptr == '*') {
        ptr++;
        value *= parseFactor();
      } else if (*ptr == '/') {
        ptr++;
        double divisor = parseFactor();
        if (divisor == 0.0) {
          ok = false;
          errorPos = ptr;
          return 0.0;
        }
        value /= divisor;
      } else {
        break;
      }
    }
    return value;
  }

  double parseExpression() {
    double value = parseTerm();
    while (ok) {
      skipSpaces(ptr);
      if (*ptr == '+') {
        ptr++;
        value += parseTerm();
      } else if (*ptr == '-') {
        ptr++;
        value -= parseTerm();
      } else {
        break;
      }
    }
    return value;
  }
};

static bool looksLikeMathExpression(const String &query) {
  if (query.isEmpty()) {
    return false;
  }
  bool hasDigit = false;
  for (size_t i = 0; i < (size_t)query.length(); i++) {
    char c = query[i];
    if (isdigit((unsigned char)c)) {
      hasDigit = true;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
        c == '+' || c == '-' || c == '*' || c == '/' ||
        c == '.' || c == ',' || c == '(' || c == ')') {
      continue;
    }
    return false;
  }
  return hasDigit;
}

static bool evaluateMathExpression(const String &query, double &result) {
  String expr = query;
  expr.replace(',', '.');
  ExpressionParser parser;
  parser.ptr = expr.c_str();
  parser.ok = true;
  parser.errorPos = parser.ptr;
  result = parser.parseExpression();
  ExpressionParser::skipSpaces(parser.ptr);
  if (!parser.ok || *parser.ptr != '\0') {
    return false;
  }
  return true;
}

// ------------------------------ Wikipedia answer ------------------------------

static bool fetchWikipediaSummary(const String &query, const String &lang, String &outText) {
  outText = "";

  String searchUrl =
    "https://" + lang + ".wikipedia.org/w/api.php?action=opensearch&limit=1&namespace=0&format=json&search=" +
    urlEncode(query);

  String searchBody;
  if (!httpGetText(searchUrl, searchBody)) {
    return false;
  }

  String title = extractFirstOpenSearchTitle(searchBody);
  title = trimCopy(title);
  if (title.isEmpty()) {
    return false;
  }

  String summaryUrl =
    "https://" + lang + ".wikipedia.org/api/rest_v1/page/summary/" + urlEncode(title);

  String summaryBody;
  if (!httpGetText(summaryUrl, summaryBody)) {
    return false;
  }

  String extract = jsonGetString(summaryBody, "extract");
  extract = normalizeSpaces(extract);
  if (extract.isEmpty()) {
    return false;
  }

  String description = normalizeSpaces(jsonGetString(summaryBody, "description"));
  if (!description.isEmpty()) {
    outText = title + " — " + description + ". " + extract;
  } else {
    outText = title + ". " + extract;
  }
  return true;
}

static String truncateForDisplay(const String &input, int maxChars) {
  if (utf8Length(input) <= maxChars) {
    return input;
  }
  String truncated = utf8Head(input, maxChars);
  truncated = utf8RemoveLastChar(truncated);
  truncated += "...";
  return truncated;
}

static bool buildInternetAnswer(const String &query, String &answerOut) {
  answerOut = "";
  String q = trimCopy(query);
  if (q.isEmpty()) {
    return false;
  }

  bool useRussian = containsCyrillic(q);

  if (looksLikeMathExpression(q)) {
    double value = 0.0;
    if (evaluateMathExpression(q, value)) {
      char buffer[64];
      dtostrf(value, 0, 4, buffer);
      String number = String(buffer);
      while (number.endsWith("0")) {
        number.remove(number.length() - 1);
      }
      if (number.endsWith(".")) {
        number.remove(number.length() - 1);
      }
      answerOut = useRussian
                    ? ("Локальный расчёт: " + number)
                    : ("Local calculation: " + number);
      return true;
    }
  }

  String wikiText;
  if (fetchWikipediaSummary(q, useRussian ? "ru" : "en", wikiText)) {
    answerOut = useRussian
                  ? ("Сводка из интернета: " + wikiText + "\n\nИсточник: Wikipedia")
                  : ("Internet summary: " + wikiText + "\n\nSource: Wikipedia");
    answerOut = truncateForDisplay(answerOut, MAX_RESPONSE_CHARS);
    return true;
  }

  if (!useRussian && fetchWikipediaSummary(q, "ru", wikiText)) {
    answerOut = "Internet summary: " + wikiText + "\n\nSource: Wikipedia";
    answerOut = truncateForDisplay(answerOut, MAX_RESPONSE_CHARS);
    return true;
  }

  if (useRussian) {
    answerOut =
      "Не удалось получить короткий ответ без внешнего AI/API. "
      "Для настоящего чат-ИИ на ESP32 нужен внешний сервис, а в этой прошивке используются только открытые интернет-источники без ключей.";
  } else {
    answerOut =
      "No short answer was found without an external AI/API. "
      "A real LLM chat on ESP32 requires an external service, and this firmware only uses open web sources without keys.";
  }
  answerOut = truncateForDisplay(answerOut, MAX_RESPONSE_CHARS);
  return true;
}

// ------------------------------ Wi-Fi ------------------------------

static void loadSavedWifi() {
  prefs.begin("oledchat", true);
  savedSsid = prefs.getString("ssid", "");
  savedPassword = prefs.getString("pass", "");
  prefs.end();
}

static void saveWifiCredentials(const String &ssid, const String &password) {
  prefs.begin("oledchat", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", password);
  prefs.end();
  savedSsid = ssid;
  savedPassword = password;
}

static void setBusyScreen(const String &title, const String &line1, const String &line2 = "") {
  busyTitle = title;
  busyLine1 = line1;
  busyLine2 = line2;
  currentScreen = SCREEN_BUSY;
}

static void showMessage(const String &title, const String &body, ScreenState returnScreen, unsigned long autoCloseMs = 0) {
  messageBox.title = title;
  messageBox.body = body;
  messageBox.returnScreen = returnScreen;
  messageBox.autoCloseAt = autoCloseMs ? (millis() + autoCloseMs) : 0;
  currentScreen = SCREEN_MESSAGE;
}

static bool connectToWifi(const String &ssid, const String &password, bool saveIfSuccess, bool showWrongPassword) {
  setBusyScreen("Wi-Fi", "Подключение...", ssid);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.disconnect(false, true);
  delay(150);
  WiFi.begin(ssid.c_str(), password.c_str());

  unsigned long started = millis();
  while (millis() - started < 18000UL) {
    updateButtons();
    display.clearBuffer();
    drawLeftRight("Wi-Fi", String((millis() / 250) % 4 + 1), lineY(0));
    drawCentered("Подключение...", lineY(2));
    drawCentered(fitTextToWidth(ssid, SCREEN_WIDTH - 2), lineY(4));
    drawCentered(String((millis() - started) / 1000) + " sec", lineY(6));
    display.sendBuffer();

    wl_status_t status = WiFi.status();
    if (status == WL_CONNECTED) {
      internetProbeValid = false;
      if (saveIfSuccess) {
        saveWifiCredentials(ssid, password);
      }
      return true;
    }
    if (status == WL_CONNECT_FAILED) {
      break;
    }
    delay(80);
  }

  WiFi.disconnect(false, false);
  internetProbeValid = false;

  if (showWrongPassword) {
    showMessage("Ошибка", "Неправильный пароль", SCREEN_KEYBOARD);
  } else {
    showMessage("Ошибка", "Не удалось подключиться к сети", SCREEN_WIFI_LIST);
  }
  return false;
}

static void tryAutoConnectSavedWifi() {
  loadSavedWifi();
  if (savedSsid.isEmpty()) {
    return;
  }
  connectToWifi(savedSsid, savedPassword, false, false);
  currentScreen = SCREEN_MAIN_MENU;
}

static void scanWifiNetworks() {
  setBusyScreen("Wi-Fi", "Сканирование...", "");
  display.clearBuffer();
  drawCentered("Сканирование...", lineY(3));
  display.sendBuffer();
  delay(25);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  int found = WiFi.scanNetworks(false, true);
  wifiCount = 0;

  if (found > 0) {
    int limit = found < MAX_WIFI_NETWORKS ? found : MAX_WIFI_NETWORKS;
    for (int i = 0; i < limit; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.isEmpty()) {
        ssid = "<hidden>";
      }
      wifiEntries[wifiCount].ssid = ssid;
      wifiEntries[wifiCount].rssi = WiFi.RSSI(i);
      wifiEntries[wifiCount].authMode = WiFi.encryptionType(i);
      wifiCount++;
    }
  }

  if (wifiCursor >= wifiCount) {
    wifiCursor = wifiCount > 0 ? wifiCount - 1 : 0;
  }
  if (wifiScroll > wifiCursor) {
    wifiScroll = wifiCursor;
  }
  if (wifiCursor >= wifiScroll + WIFI_LIST_VISIBLE) {
    wifiScroll = wifiCursor - WIFI_LIST_VISIBLE + 1;
  }

  WiFi.scanDelete();
  currentScreen = SCREEN_WIFI_LIST;
}

// ------------------------------ Keyboard ------------------------------

static int getKeyboardRowLength(int row) {
  if (row == KEYBOARD_ROWS) {
    return COMMAND_COUNT;
  }

  const char *source = nullptr;
  if (keyboard.layer == KB_LAYER_SYMBOLS) {
    source = SYMBOL_ROWS[row];
  } else if (keyboard.language == KB_LANG_RU) {
    source = (keyboard.shift == SHIFT_LOWER) ? RU_MAIN_LOWER[row] : RU_MAIN_UPPER[row];
  } else {
    source = (keyboard.shift == SHIFT_LOWER) ? EN_MAIN_LOWER[row] : EN_MAIN_UPPER[row];
  }

  return utf8Length(String(source));
}

static String getKeyboardKey(int row, int col) {
  if (row < 0 || row >= KEYBOARD_ROWS) {
    return "";
  }

  const char *source = nullptr;
  if (keyboard.layer == KB_LAYER_SYMBOLS) {
    source = SYMBOL_ROWS[row];
  } else if (keyboard.language == KB_LANG_RU) {
    source = (keyboard.shift == SHIFT_LOWER) ? RU_MAIN_LOWER[row] : RU_MAIN_UPPER[row];
  } else {
    source = (keyboard.shift == SHIFT_LOWER) ? EN_MAIN_LOWER[row] : EN_MAIN_UPPER[row];
  }
  return utf8CharAt(String(source), col);
}

static String getShiftLabel() {
  if (keyboard.shift == SHIFT_LOWER) return "aA";
  if (keyboard.shift == SHIFT_ONCE) return "A1";
  return "AA";
}

static void normalizeKeyboardCursor(int previousRowLength = -1) {
  int rowLength = getKeyboardRowLength(keyboard.row);
  if (rowLength <= 0) {
    keyboard.col = 0;
    return;
  }

  if (previousRowLength > 1 && rowLength > 1) {
    keyboard.col = (keyboard.col * (rowLength - 1) + (previousRowLength - 1) / 2) / (previousRowLength - 1);
  }
  keyboard.col = clampInt(keyboard.col, 0, rowLength - 1);
}

static void openWifiPasswordKeyboard(const String &ssid) {
  keyboard.mode = KB_MODE_WIFI_PASSWORD;
  keyboard.language = KB_LANG_EN;
  keyboard.layer = KB_LAYER_MAIN;
  keyboard.shift = SHIFT_LOWER;
  keyboard.returnScreen = SCREEN_WIFI_LIST;
  keyboard.title = "Wi-Fi: " + ssid;
  keyboard.value = "";
  keyboard.wifiSsid = ssid;
  keyboard.maxChars = 64;
  keyboard.row = 0;
  keyboard.col = 0;
  currentScreen = SCREEN_KEYBOARD;
}

static void openChatKeyboard() {
  keyboard.mode = KB_MODE_CHAT;
  keyboard.language = (lastChatLanguage == "EN") ? KB_LANG_EN : KB_LANG_RU;
  keyboard.layer = KB_LAYER_MAIN;
  keyboard.shift = SHIFT_LOWER;
  keyboard.returnScreen = SCREEN_MAIN_MENU;
  keyboard.title = "AI chat";
  keyboard.value = "";
  keyboard.wifiSsid = "";
  keyboard.maxChars = MAX_INPUT_CHARS;
  keyboard.row = 0;
  keyboard.col = 0;
  currentScreen = SCREEN_KEYBOARD;
}

static void keyboardInsert(const String &text) {
  if (utf8Length(keyboard.value) >= keyboard.maxChars) {
    return;
  }
  keyboard.value += text;
  if (keyboard.shift == SHIFT_ONCE && keyboard.layer == KB_LAYER_MAIN) {
    keyboard.shift = SHIFT_LOWER;
  }
}

static void handleKeyboardSubmit() {
  String value = trimCopy(keyboard.value);

  if (keyboard.mode == KB_MODE_WIFI_PASSWORD) {
    bool ok = connectToWifi(keyboard.wifiSsid, keyboard.value, true, true);
    if (ok) {
      showMessage("Wi-Fi", "Подключение выполнено", SCREEN_MAIN_MENU, 1200);
    }
    return;
  }

  if (value.isEmpty()) {
    return;
  }

  if (WiFi.status() != WL_CONNECTED || !internetIsAvailable(true)) {
    showMessage("AI chat", "Нету подключения к интернету", SCREEN_MAIN_MENU);
    return;
  }

  setBusyScreen("AI chat", "Сбор ответа...", "");
  display.clearBuffer();
  drawCentered("Сбор ответа...", lineY(3));
  display.sendBuffer();
  delay(20);

  String answer;
  if (buildInternetAnswer(value, answer)) {
    responseText = answer;
    lastChatLanguage = containsCyrillic(value) ? "RU" : "EN";
    clearWrappedLines();
    currentScreen = SCREEN_RESPONSE;
  } else {
    showMessage("AI chat", "Не удалось получить ответ", SCREEN_MAIN_MENU);
  }
}

static void handleKeyboardCommand(int index) {
  switch (index) {
    case 0:
      if (keyboard.layer == KB_LAYER_SYMBOLS) {
        return;
      }
      if (keyboard.shift == SHIFT_LOWER) {
        keyboard.shift = SHIFT_ONCE;
      } else if (keyboard.shift == SHIFT_ONCE) {
        keyboard.shift = SHIFT_LOCK;
      } else {
        keyboard.shift = SHIFT_LOWER;
      }
      break;
    case 1:
      if (keyboard.mode == KB_MODE_CHAT) {
        keyboard.language = (keyboard.language == KB_LANG_EN) ? KB_LANG_RU : KB_LANG_EN;
      }
      break;
    case 2:
      keyboard.layer = (keyboard.layer == KB_LAYER_MAIN) ? KB_LAYER_SYMBOLS : KB_LAYER_MAIN;
      break;
    case 3:
      keyboardInsert(" ");
      break;
    case 4:
      keyboard.value = utf8RemoveLastChar(keyboard.value);
      break;
    case 5:
      handleKeyboardSubmit();
      break;
  }
}

// ------------------------------ Response pagination ------------------------------

static void paginateResponse() {
  clearWrappedLines();

  String work = responseText;
  work.replace("\r", "");

  String paragraph = "";
  for (int i = 0; i <= work.length(); i++) {
    bool end = (i == work.length());
    char c = end ? '\n' : work[i];

    if (c == '\n') {
      String line = "";
      String word = "";

      if (trimCopy(paragraph).isEmpty()) {
        if (responseLineCount < MAX_WRAPPED_LINES) {
          responseLines[responseLineCount++] = "";
        }
      } else {
        for (int j = 0; j <= paragraph.length(); j++) {
          bool wordEnd = (j == paragraph.length() || paragraph[j] == ' ');
          if (!wordEnd) {
            word += paragraph[j];
          } else {
            if (!word.isEmpty()) {
              String candidate = line.isEmpty() ? word : line + " " + word;
              if (display.getUTF8Width(candidate.c_str()) <= SCREEN_WIDTH - 2) {
                line = candidate;
              } else {
                if (!line.isEmpty() && responseLineCount < MAX_WRAPPED_LINES) {
                  responseLines[responseLineCount++] = line;
                }
                if (display.getUTF8Width(word.c_str()) <= SCREEN_WIDTH - 2) {
                  line = word;
                } else {
                  String part = "";
                  int count = utf8Length(word);
                  for (int k = 0; k < count; k++) {
                    String ch = utf8CharAt(word, k);
                    String partCandidate = part + ch;
                    if (display.getUTF8Width(partCandidate.c_str()) <= SCREEN_WIDTH - 2 || part.isEmpty()) {
                      part = partCandidate;
                    } else {
                      if (responseLineCount < MAX_WRAPPED_LINES) {
                        responseLines[responseLineCount++] = part;
                      }
                      part = ch;
                    }
                  }
                  line = part;
                }
              }
              word = "";
            }
          }
        }
        if (!line.isEmpty() && responseLineCount < MAX_WRAPPED_LINES) {
          responseLines[responseLineCount++] = line;
        }
      }
      paragraph = "";
      if (responseLineCount >= MAX_WRAPPED_LINES) {
        break;
      }
    } else {
      paragraph += c;
    }
  }

  if (responseLineCount == 0) {
    responseLines[0] = "-";
    responseLineCount = 1;
  }
  responsePages = (responseLineCount + RESPONSE_LINES_PER_PAGE - 1) / RESPONSE_LINES_PER_PAGE;
  if (responsePages <= 0) {
    responsePages = 1;
  }
  responsePage = clampInt(responsePage, 0, responsePages - 1);
}

// ------------------------------ Rendering ------------------------------

static void renderSplash() {
  display.clearBuffer();
  drawCentered("ESP32 OLED", lineY(2));
  drawCentered("Wi-Fi + AI chat", lineY(4));
  display.sendBuffer();
}

static void renderMainMenu() {
  display.clearBuffer();

  String statusLeft = (WiFi.status() == WL_CONNECTED) ? "online" : "offline";
  String statusRight = (WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : "";
  drawLeftRight(statusLeft, statusRight, lineY(0));

  if (mainMenuIndex == 0) {
    drawSelectedTextLine("Wi-Fi", 18, 10);
    drawCentered("AI chat", lineY(5));
  } else {
    drawCentered("Wi-Fi", lineY(3));
    drawSelectedTextLine("AI chat", 34, 10);
  }

  drawCentered("OK - open", lineY(7));
  display.sendBuffer();
}

static void renderWifiList() {
  display.clearBuffer();
  drawLeftRight("Wi-Fi", String(wifiCount), lineY(0));

  if (wifiCount == 0) {
    drawCentered("Сети не найдены", lineY(3));
    drawCentered("RIGHT - scan", lineY(5));
    display.sendBuffer();
    return;
  }

  for (int i = 0; i < WIFI_LIST_VISIBLE; i++) {
    int index = wifiScroll + i;
    if (index >= wifiCount) {
      break;
    }

    String line = wifiEntries[index].ssid;
    if (wifiEntries[index].authMode != WIFI_AUTH_OPEN) {
      line += " *";
    }

    int top = 8 + i * 8;
    if (index == wifiCursor) {
      display.drawBox(0, top - 1, SCREEN_WIDTH, 8);
      display.setDrawColor(0);
      display.drawUTF8(0, top + 6, fitTextToWidth(line, SCREEN_WIDTH - 2).c_str());
      display.setDrawColor(1);
    } else {
      display.drawUTF8(0, top + 6, fitTextToWidth(line, SCREEN_WIDTH - 2).c_str());
    }
  }

  display.sendBuffer();
}

static void renderKeyboard() {
  display.clearBuffer();

  drawLeftRight(keyboard.title, "", lineY(0));

  String counter = String(utf8Length(keyboard.value)) + "/" + String(keyboard.maxChars);
  String preview = keyboard.value.isEmpty() ? "" : utf8Tail(keyboard.value, 18);
  preview = fitTextToWidth(preview, SCREEN_WIDTH - display.getUTF8Width(counter.c_str()) - 4, true);
  drawLeftRight(preview, counter, lineY(1));

  for (int row = 0; row < KEYBOARD_ROWS; row++) {
    int keyCount = getKeyboardRowLength(row);
    if (keyCount <= 0) {
      continue;
    }
    int topY = 16 + row * 8;
    int cellW = SCREEN_WIDTH / keyCount;
    if (cellW <= 0) cellW = 1;

    for (int col = 0; col < keyCount; col++) {
      bool selected = (keyboard.row == row && keyboard.col == col);
      int x = col * cellW;
      int w = (col == keyCount - 1) ? (SCREEN_WIDTH - x) : cellW;
      String key = getKeyboardKey(row, col);
      int textW = display.getUTF8Width(key.c_str());
      int textX = x + ((w - textW) / 2);
      if (selected) {
        display.drawBox(x, topY, w, 8);
        display.setDrawColor(0);
      }
      display.drawUTF8(textX, topY + 7, key.c_str());
      if (selected) {
        display.setDrawColor(1);
      }
    }
  }

  String commands[COMMAND_COUNT];
  commands[0] = getShiftLabel();
  commands[1] = (keyboard.mode == KB_MODE_CHAT) ? ((keyboard.language == KB_LANG_EN) ? "EN" : "RU") : "EN";
  commands[2] = (keyboard.layer == KB_LAYER_MAIN) ? "#?" : "ABC";
  commands[3] = "SP";
  commands[4] = "DEL";
  commands[5] = "OK";

  int cmdTopY = 56;
  int cmdW = SCREEN_WIDTH / COMMAND_COUNT;
  for (int i = 0; i < COMMAND_COUNT; i++) {
    int x = i * cmdW;
    int w = (i == COMMAND_COUNT - 1) ? (SCREEN_WIDTH - x) : cmdW;
    bool selected = (keyboard.row == KEYBOARD_ROWS && keyboard.col == i);
    int tw = display.getUTF8Width(commands[i].c_str());
    int tx = x + ((w - tw) / 2);
    if (selected) {
      display.drawBox(x, cmdTopY, w, 8);
      display.setDrawColor(0);
    }
    display.drawUTF8(tx, cmdTopY + 7, commands[i].c_str());
    if (selected) {
      display.setDrawColor(1);
    }
  }

  display.sendBuffer();
}

static void renderBusy() {
  display.clearBuffer();
  char spinnerChars[4] = {'|', '/', '-', '\\'};
  String spinner(1, spinnerChars[(millis() / 180) % 4]);
  drawLeftRight(busyTitle, spinner, lineY(0));
  drawCentered(busyLine1, lineY(3));
  drawCentered(busyLine2, lineY(5));
  display.sendBuffer();
}

static void renderResponse() {
  paginateResponse();

  display.clearBuffer();
  drawLeftRight("AI chat", String(responsePage + 1) + "/" + String(responsePages), lineY(0));

  int start = responsePage * RESPONSE_LINES_PER_PAGE;
  for (int i = 0; i < RESPONSE_LINES_PER_PAGE; i++) {
    int index = start + i;
    if (index >= responseLineCount) {
      break;
    }
    display.drawUTF8(0, lineY(i + 1), responseLines[index].c_str());
  }

  display.sendBuffer();
}

static void renderMessage() {
  display.clearBuffer();
  drawLeftRight(messageBox.title, "", lineY(0));
  drawMessageBody(messageBox.body, 0, 7);
  display.sendBuffer();
}

static void renderCurrentScreen() {
  display.setFont(u8g2_font_5x7_t_cyrillic);
  display.setFontMode(1);
  display.setDrawColor(1);

  switch (currentScreen) {
    case SCREEN_SPLASH: renderSplash(); break;
    case SCREEN_MAIN_MENU: renderMainMenu(); break;
    case SCREEN_WIFI_LIST: renderWifiList(); break;
    case SCREEN_KEYBOARD: renderKeyboard(); break;
    case SCREEN_BUSY: renderBusy(); break;
    case SCREEN_RESPONSE: renderResponse(); break;
    case SCREEN_MESSAGE: renderMessage(); break;
  }
}

// ------------------------------ Screen handlers ------------------------------

static void handleMainMenu() {
  if (takePressOrRepeat(BTN_UP) || takePressOrRepeat(BTN_DOWN)) {
    mainMenuIndex = 1 - mainMenuIndex;
  }

  if (takeClick(BTN_OK)) {
    if (mainMenuIndex == 0) {
      scanWifiNetworks();
    } else {
      if (WiFi.status() != WL_CONNECTED || !internetIsAvailable(true)) {
        showMessage("AI chat", "Нету подключения к интернету", SCREEN_MAIN_MENU);
      } else {
        openChatKeyboard();
      }
    }
  }
}

static void handleWifiList() {
  if (takePressOrRepeat(BTN_UP) && wifiCount > 0) {
    wifiCursor--;
    if (wifiCursor < 0) wifiCursor = wifiCount - 1;
  }
  if (takePressOrRepeat(BTN_DOWN) && wifiCount > 0) {
    wifiCursor++;
    if (wifiCursor >= wifiCount) wifiCursor = 0;
  }
  if (wifiCursor < wifiScroll) {
    wifiScroll = wifiCursor;
  }
  if (wifiCursor >= wifiScroll + WIFI_LIST_VISIBLE) {
    wifiScroll = wifiCursor - WIFI_LIST_VISIBLE + 1;
  }

  if (takeClick(BTN_RIGHT)) {
    scanWifiNetworks();
    return;
  }

  if (takeClick(BTN_OK) && wifiCount > 0) {
    WifiEntry &entry = wifiEntries[wifiCursor];
    if (entry.authMode == WIFI_AUTH_OPEN) {
      if (connectToWifi(entry.ssid, "", true, false)) {
        showMessage("Wi-Fi", "Подключение выполнено", SCREEN_MAIN_MENU, 1200);
      }
    } else {
      openWifiPasswordKeyboard(entry.ssid);
    }
  }

  if (takeClick(BTN_BACK) || takeLong(BTN_BACK)) {
    currentScreen = SCREEN_MAIN_MENU;
  }
}

static void handleKeyboard() {
  if (takeLong(BTN_BACK)) {
    currentScreen = keyboard.returnScreen;
    return;
  }

  if (takeClick(BTN_BACK)) {
    keyboard.value = utf8RemoveLastChar(keyboard.value);
  }

  if (takePressOrRepeat(BTN_LEFT)) {
    int rowLength = getKeyboardRowLength(keyboard.row);
    if (rowLength > 0) {
      keyboard.col--;
      if (keyboard.col < 0) {
        keyboard.col = rowLength - 1;
      }
    }
  }

  if (takePressOrRepeat(BTN_RIGHT)) {
    int rowLength = getKeyboardRowLength(keyboard.row);
    if (rowLength > 0) {
      keyboard.col++;
      if (keyboard.col >= rowLength) {
        keyboard.col = 0;
      }
    }
  }

  if (takePressOrRepeat(BTN_UP)) {
    int prevLen = getKeyboardRowLength(keyboard.row);
    keyboard.row--;
    if (keyboard.row < 0) {
      keyboard.row = KEYBOARD_ROWS;
    }
    normalizeKeyboardCursor(prevLen);
  }

  if (takePressOrRepeat(BTN_DOWN)) {
    int prevLen = getKeyboardRowLength(keyboard.row);
    keyboard.row++;
    if (keyboard.row > KEYBOARD_ROWS) {
      keyboard.row = 0;
    }
    normalizeKeyboardCursor(prevLen);
  }

  if (takeClick(BTN_OK)) {
    if (keyboard.row == KEYBOARD_ROWS) {
      handleKeyboardCommand(keyboard.col);
    } else {
      keyboardInsert(getKeyboardKey(keyboard.row, keyboard.col));
    }
  }
}

static void handleResponse() {
  bool next = takePressOrRepeat(BTN_RIGHT) || takePressOrRepeat(BTN_DOWN);
  bool prev = takePressOrRepeat(BTN_LEFT) || takePressOrRepeat(BTN_UP);

  if (next && responsePage < responsePages - 1) {
    responsePage++;
  }
  if (prev && responsePage > 0) {
    responsePage--;
  }

  if (takeLong(BTN_BACK)) {
    currentScreen = SCREEN_MAIN_MENU;
  }
}

static void handleMessage() {
  if (messageBox.autoCloseAt != 0 && millis() >= messageBox.autoCloseAt) {
    currentScreen = messageBox.returnScreen;
    return;
  }

  if (takeClick(BTN_OK) || takeClick(BTN_BACK) || takeLong(BTN_BACK)) {
    currentScreen = messageBox.returnScreen;
  }
}

// ------------------------------ Setup / loop ------------------------------

void setup() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(400000);

  uint8_t oledAddress = detectOledAddress();
  display.setI2CAddress(oledAddress << 1);
  display.begin();
  display.enableUTF8Print();
  display.setFont(u8g2_font_5x7_t_cyrillic);

  initButtons();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  renderCurrentScreen();
  delay(700);

  currentScreen = SCREEN_BUSY;
  setBusyScreen("Wi-Fi", "Автоподключение...", "");
  renderCurrentScreen();
  tryAutoConnectSavedWifi();
  currentScreen = SCREEN_MAIN_MENU;
}

void loop() {
  updateButtons();

  switch (currentScreen) {
    case SCREEN_SPLASH:
      currentScreen = SCREEN_MAIN_MENU;
      break;
    case SCREEN_MAIN_MENU:
      handleMainMenu();
      break;
    case SCREEN_WIFI_LIST:
      handleWifiList();
      break;
    case SCREEN_KEYBOARD:
      handleKeyboard();
      break;
    case SCREEN_BUSY:
      break;
    case SCREEN_RESPONSE:
      handleResponse();
      break;
    case SCREEN_MESSAGE:
      handleMessage();
      break;
  }

  renderCurrentScreen();
  delay(16);
}
