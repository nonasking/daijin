// 14-daijin — AI 음성 대화 친구 디바이스 (Phase 2)
// 평소에는 대기(잠)다: 듣지 않고 화면도 꺼져 있다. BOOT 을 짧게 누르면 깨어나 버튼 없이 듣고, 다시 누르면 잔다 (2026-12-22).
// BOOT 을 1초 길게 누르면 깨우지 않고 한마디만 녹음한다. 말이 끝나면(1.5초 무음) 알아서 끝나고, 한 번 더 눌러도 끝 (최소 1초, 20초에서 자동 컷)
// → IMA ADPCM 청크로 HiveMQ 발행(daijin/audio/in)
// 브레인 답(daijin/audio/out ADPCM 청크)을 받는 대로 지터 버퍼를 거쳐 스피커로 스트리밍 재생
// 프로토콜: docs/chunking-protocol.md — [clipId:1][seq:2 BE][flags:1 (bit0=마지막, bit1=ADPCM)][ADPCM<=2048B]
//   헤더만 있는 마지막 청크 = "답할 것 없음" (브레인이 무음·환청으로 버린 클립): 짧게 알리고 대기로 돌아간다
//
// 배선(검증 완료):
//   INMP441  마이크: WS=1, SCK=2, SD=42, L/R=GND, VDD=3.3V  (32비트 프레임 필수)
//   Audio Converter & Amplifier: BCK=14, LCK=12, DIN=13, VCC=5V, SCK=미연결, 스피커=L+/L-
// LED: 파랑깜빡=WiFi / 보라=MQTT연결 / 초록=녹음(말하세요) / 노랑=업로드 / 청록=재생 / 빨강=오류
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ESP_I2S.h>
#include <time.h>
#include "secrets.h"     // WIFI_SSID/PASS, MQTT_HOST/PORT/USER/PASS
#include "ca_cert.h"     // ISRG Root X1 (Let's Encrypt)
#include "tls_time.h"    // 시계 맞추기: NTP, 막히면 HTTP Date (인증서 검증을 끄지 않기 위해)
#include "broker_choice.h" // 클라우드에 못 붙으면 집 우체국으로 (secrets.h 에 MQTT_LOCAL_HOST 가 있을 때만)
#include "ota.h"           // ota:<url>:<sha256> 명령 (daijin/cmd): HTTPS 로 받아 검증하고 갈아 끼움 (USB 없이 갱신)

// 시각을 끝내 못 맞췄을 때 인증서 검증 없이라도 붙을지. 0(기본) = 붙지 않고 시각이 잡힐 때까지 계속 시도한다.
// 1 로 빌드하면 예전처럼 검증 없이 붙는다: 같은 망의 누구든 브로커 행세로 MQTT 비밀번호를 가로챌 수 있으니 급할 때만.
#ifndef ALLOW_INSECURE_TLS
#define ALLOW_INSECURE_TLS 0
#endif
#include "face_types.h"  // OLED 얼굴 상태 enum

#define RGB_PIN 48
#define BTN     0
// 마이크 (INMP441)
#define MIC_WS  1
#define MIC_SCK 2
#define MIC_SD  42
// 스피커 (앰프 모듈)
#define SPK_LRC 12
#define SPK_DIN 13
#define SPK_BCK 14

#define T_AUDIO_IN  "daijin/audio/in"
#define T_AUDIO_OUT "daijin/audio/out"
#define T_STATUS    "daijin/status"
#define T_STATE_OTA "daijin/ota"          // 기기 → 브레인/맥: OTA 결과 (retained). 성공은 재부팅 뒤 status 의 fw 로 보인다
#define T_MOOD      "daijin/mood"         // 브레인 → 기기 (retained JSON): 평소 눈에 드러나는 기분. voice/mood.py 가 실제 값에서 계산한다
#define T_CMD       "daijin/cmd"          // 브레인/맥 → 기기: ota, talk:on|off, who:daijin|aster. ACL 에서 device 가 읽을 수 있는 토픽
String pendingCmd;                      // 콜백은 받아만 두고 loop() 가 실행한다 (OTA 는 길다)

const int   SR        = 16000;
const size_t CHUNK    = 4096;                  // 수신 페이로드 상한이자 I2S 로 한 번에 쓰는 PCM 크기 (0.128초)
const size_t HDR      = 4;

WiFiMulti wifiMulti;      // 홈 WiFi + 아이폰 핫스팟 중 잡히는 곳 자동 접속
WiFiClientSecure tls;
PubSubClient mqtt(tls);
BrokerChoice broker;
I2SClass i2sMic, i2sSpk;
uint8_t clipId = 0;
bool playing = false;
bool statusDue = false;   // true 면 다음 loop 에서 상태를 바로 발행 (접속 직후)

inline void led(uint8_t r,uint8_t g,uint8_t b){ neopixelWrite(RGB_PIN,r,g,b); }
#define LED_IDLE led(0,5,0)                     // 은은한 초록 = 대기(잠. 전원은 들어와 있다)

// ---------- 얼굴: SSD1306 128x64 I2C OLED (SDA=8, SCL=9, 주소 0x3C) ----------
// 눈 두 개가 전부다(FluxGarage RoboEyes: 깜빡임·시선 이동·표정을 프레임마다 보간해 그린다). 파이프라인 단계는 눈으로 말한다.
// 한 몸에 사는 둘을 눈 모양으로 가른다 (2026-12-10): 아스타는 동그란 눈, 다이진은 같은 자리 같은 크기의 네모다 (둘 다 RoboEyes,
// 모서리만 다르다. 눈동자는 없다). 다이진에게는 기분이 없어서 웃는 눈도 처진 눈도 없다.
// 눈은 제자리에 있다 (2026-12-11, 사람의 결정: 창이 작으니 좌우로 옮겨 다니거나 흔들리지 않고, 사람 눈처럼 모양과 표정만 바뀐다).
//   아스타: 듣는 중 = 커진다. 보내는 중 = "-" 처럼 가늘게 뜬다. 생각 중 = 조금 가늘어진 채 위로 올라간다 (눈을 위로 뜨고 골똘히).
//           가라앉은 기분 = 윗눈꺼풀이 수평으로 반쯤 내려온다. 못 알아들었을 때 = 빠르게 두 번 깜빡인다.
//   다이진: 평소에는 깜빡이지 않는다. 말하는 동안에도 네모 그대로다. 일하는 동안에만 로딩 표시처럼 네모들이 한 줄로 옆으로 흘러간다 (drawDaijin).
// 기본은 비서의 네모 눈이다 (2026-12-22, 사람의 결정: 평소에 받는 쪽이 다이진). 브레인이 "mind:aster" 를 보내면 아스타의 눈이 되고
// "mind:daijin" 이 올 때까지 간다. 차례의 주인은 브레인이다: 깨어날 때와 차례가 바뀔 때마다 알려 온다.
// "who:daijin": 아스타의 차례에 이름으로 부른 한마디. 그 답을 생각하고 말하는 동안만 네모이고, 말이 끝나면 스스로 아스타의 눈으로 돌아간다.
// 대기(잠)일 때는 누구의 눈이든 감았다가 화면이 꺼진다. 대기 중에 말이 나오면(먼저 건 말, 알림) 그동안만 켜진다.
// OLED가 안 꽂혀 있으면 자동으로 건너뛴다(hasFace=false).
// 프레임마다 I2C로 1KB(≈25ms)가 나가므로 프레임 수를 상태별로 묶는다: 평소 12fps, 말하거나 올리는 동안 6fps(예전 입 애니메이션과 같은 간격,
// 언더런 0회 실측). 그 사이 loop() 는 막히지 않는다(update 는 간격이 안 됐으면 바로 돌아온다).
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <FluxGarage_RoboEyes.h>
#define OLED_SDA 8
#define OLED_SCL 9
// RoboEyes 는 프레임마다 display() 로 화면을 내보낸다. 그 위에 눈동자를 얹으려면 두 번 내보내야 하니(I2C 두 배),
// display() 를 빈 함수로 가린 캔버스를 넘긴다: 라이브러리는 버퍼에만 그리고, 눈동자를 얹은 뒤 flush() 로 한 번만 내보낸다.
// 그리는 것은 전부 FACE_TOP 줄만큼 아래로 내려 찍는다 (2026-12-10). 몸의 창(9mm, 53줄쯤)이 화면 가운데보다 아래에 나 있어서
// 눈이 창 위쪽에 붙어 보였다: 사람이 1mm 내려 달라고 했고, 0.96인치 화면에서 1mm 는 6줄이다. 그래서 화면 위쪽 12줄은 쓰지 않고
// 아래 FACE_H 줄만 얼굴의 자리로 삼는다: 가운데가 6줄 내려가고, 눈이 위나 아래를 볼 때도 창과 화면 밖으로 나가지 않는다.
const int FACE_TOP = 12, FACE_H = 64 - FACE_TOP;
// 화면이 창에 빗겨 끼워졌을 때는 그리는 것을 전부 FACE_LEFT 칸만큼 왼쪽(앞에서 볼 때)으로 옮겨 찍는다 (1mm ≈ 6칸).
// 2026-12-14 에 6 으로 뒀다가 12-15 에 오른쪽으로 1mm 되돌려 0 이다. 다시 빗기면 이 숫자만 바꾼다 (오른쪽은 음수).
const int FACE_LEFT = 0;
struct FaceCanvas : public Adafruit_SSD1306 {
  using Adafruit_SSD1306::Adafruit_SSD1306;
  void display() {}
  void flush() { Adafruit_SSD1306::display(); }
  void drawPixel(int16_t x, int16_t y, uint16_t c) override { Adafruit_SSD1306::drawPixel(x - FACE_LEFT, y + FACE_TOP, c); }
  void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t c) override { Adafruit_SSD1306::drawFastHLine(x - FACE_LEFT, y + FACE_TOP, w, c); }
  void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t c) override { Adafruit_SSD1306::drawFastVLine(x - FACE_LEFT, y + FACE_TOP, h, c); }
};
FaceCanvas oled(128, 64, &Wire, -1);
RoboEyes<FaceCanvas> eyes(oled);
bool hasFace = false;
Face faceState = F_IDLE;
uint32_t faceSince = 0, faceTickAt = 0;
bool faceFrame = false;
enum Mood { M_CALM, M_HAPPY, M_LOW, M_TIRED, M_SLEEP };       // daijin/mood 의 face. 평소 얼굴(F_IDLE)에만 드러난다
volatile Mood moodNow = M_CALM;
volatile bool moodDirty = false;                              // 수신 콜백이 세우고 faceTick 이 반영한다
// 눈 하나의 크기와 두 눈 사이. 아스타와 다이진이 같이 쓴다. 가로와 세로가 같다 (2026-12-11): 아스타는 원, 다이진은 정사각형.
// 미간은 눈 바깥에서 창 가장자리까지와 같게 잡았다: 창의 너비 25mm 는 이 화면의 점으로 147개쯤이고 (화면 128점보다 넓다), (147 - 2 x 32) / 3 = 28.
const int EYE_W = 32, EYE_H = 32, EYE_GAP = 28;
const int EYE_BIG = 38;                                       // 듣는 동안의 크기
const int EYE_LX = (128 - (2 * EYE_W + EYE_GAP)) / 2, EYE_RX = EYE_LX + EYE_W + EYE_GAP, EYE_Y = (FACE_H - EYE_H) / 2;   // 얼굴 자리(FACE_H) 안의 좌표
volatile uint32_t daijinAt = 0;                               // 비서가 이번 말을 받았다고 들은 때 (0 = 아스타). 수신 콜백이 적는다
const uint32_t DAIJIN_HOLD_MS = 100000;                       // 이 안에 답이 안 오면 잊는다 (THINK 의 90초보다 조금 길게)
volatile bool turnDaijin = true;                              // 누구의 차례인가. 기본은 비서 (브레인의 mind:... 가 바꾼다)
extern bool talkOn;                                           // 깨어 있나 (아래 대화 모드에서 정의). false = 대기(잠)
volatile bool mindDirty = false;                              // 누구의 눈인지가 바뀌었다: faceTick 이 지금 얼굴을 다시 차린다
uint32_t huhAt = 0;                                           // 못 알아들었다는 깜빡임을 시작한 때 (0 = 아님)
bool daijinNow() { uint32_t a = daijinAt; return turnDaijin || (a && millis() - a < DAIJIN_HOLD_MS); }
// 자는 동안에는 화면을 끈다 (2026-12-10). OLED 는 켜져 있는 시간만큼 어두워지는 부품이라, 몸을 닫고 늘 켜 두면 눈 자리가 먼저 닳는다.
// 감은 눈을 잠깐 보여 준 뒤에 끄고, 얼굴이 바뀌면(말을 걸거나 기분이 바뀌면) 바로 다시 켠다.
const uint32_t SLEEP_DARK_MS = 10000;
const uint32_t STANDBY_DARK_MS = 2500;                        // 대기로 들어가면 감은 눈을 이만큼 보여 주고 끈다
bool faceDark = false;
bool faceKeepDark = false;                                    // 대기 중에 꺼진 화면은 눈 모양이나 기분이 바뀌어도 켜지 않는다 (faceAgain)
void faceDarken(bool dark) {
  if (!hasFace || faceDark == dark) return;
  faceDark = dark; oled.ssd1306_command(dark ? SSD1306_DISPLAYOFF : SSD1306_DISPLAYON);
}

void face(Face f) {
  if (!hasFace || faceState == f) return;
  if (f == F_LISTEN || (f == F_IDLE && (faceState == F_SPEAK || faceState == F_THINK))) daijinAt = 0;   // 비서의 한마디가 끝났다, 또는 새 말을 듣는다 → 아스타
  faceState = f; faceSince = millis(); faceFrame = false; faceTickAt = 0; huhAt = 0;
  if (!faceKeepDark) faceDarken(false);                       // 어떤 얼굴로든 바뀌면 화면부터 켠다
  // 상태마다 한 번만 정한다. 이후 프레임은 RoboEyes 가 여기서 정한 목표로 눈을 움직인다.
  eyes.setIdleMode(OFF); eyes.setCuriosity(OFF); eyes.setSweat(OFF); eyes.setMood(DEFAULT);
  bool dj = daijinNow();                                      // 비서의 눈: 같은 자리 같은 크기, 모서리만 각지고 기분이 없다
  int rad = dj ? 2 : EYE_W / 2;
  eyes.setWidth(EYE_W, EYE_W); eyes.setHeight(EYE_H, EYE_H); eyes.setBorderradius(rad, rad); eyes.setPosition(DEFAULT); eyes.setAutoblinker(ON, 2, 3);
  eyes.setFramerate(12);
  switch (f) {
    case F_IDLE:                                                                         // 가운데에 머물며 가끔 깜빡인다 (2026-12-10, 사람의 결정: 둘러보지 않는다). 기분이 여기에 스민다
      if (!talkOn) { eyes.setHeight(4, 4); eyes.setBorderradius(2, 2); eyes.setAutoblinker(OFF); break; }   // 대기: 감은 눈 (곧 화면이 꺼진다)
      if (dj) { eyes.setAutoblinker(OFF); break; }                                       // 비서: 깜빡이지 않고 그대로 있다
      switch (moodNow) {
        case M_HAPPY: eyes.setMood(HAPPY); break;                                                      // 웃는 눈
        case M_LOW:   eyes.setAutoblinker(ON, 4, 3); break;                                            // 윗눈꺼풀이 반쯤 내려온다 (faceTick 이 덮는다), 느리게 깜빡
        case M_TIRED: eyes.setMood(TIRED); eyes.setAutoblinker(ON, 4, 3); break;                       // 처진 눈, 느리게 깜빡
        case M_SLEEP: eyes.setHeight(4, 4); eyes.setAutoblinker(OFF); break;                           // 감은 눈 (말을 걸면 다른 얼굴로 뜬다)
        default:      break;
      }
      break;
    case F_LISTEN: eyes.setWidth(EYE_BIG, EYE_BIG); eyes.setHeight(EYE_BIG, EYE_BIG); eyes.setBorderradius(dj ? 2 : EYE_BIG / 2, dj ? 2 : EYE_BIG / 2); eyes.setPosition(DEFAULT); break;   // 듣는 중: 눈 크게 (커진 크기로 가운데를 다시 잡는다)
    case F_UPLOAD: eyes.setHeight(6, 6); eyes.setBorderradius(dj ? 2 : 3, dj ? 2 : 3); eyes.setPosition(DEFAULT); eyes.setAutoblinker(OFF); eyes.setFramerate(6); break;   // 보내는 중: "-" 처럼 가늘게 뜬다
    case F_THINK:  if (dj) break;                                                        // 비서가 일하는 중: drawDaijin 이 그린다
                   eyes.setHeight(24, 24); eyes.setPosition(N); eyes.eyeLyNext = 2; break;   // 생각 중: 조금 가늘어진 채 위로 올라가 머문다 (창 위쪽 가장자리에서 두 줄 아래)
    case F_SPEAK:  if (!dj) eyes.setMood(HAPPY); eyes.setFramerate(6); break;            // 말하는 중: 아스타는 웃는 눈, 비서는 네모 그대로
    case F_ERROR:  eyes.setMood(TIRED); eyes.setSweat(ON); eyes.setAutoblinker(OFF); break;  // 오류: 지친 눈에 땀
  }
}
void faceAgain() {                                            // 지금 얼굴을 다시 차린다 (눈의 주인이나 기분이 바뀌었다)
  Face f = faceState;
  faceKeepDark = faceDark && f == F_IDLE && !talkOn;          // 대기로 꺼 둔 화면은 그대로 둔다
  faceState = (f == F_ERROR) ? F_IDLE : F_ERROR; face(f);
  faceKeepDark = false;
}
void faceTick() {                                             // loop() 와 녹음 루프에서 호출: 프레임 그리기 + 상태별 변화
  if (!hasFace) return;
  uint32_t now = millis();
  if (mindDirty) { mindDirty = false; faceAgain(); }          // 누구의 눈인지가 바뀌었다: 지금 얼굴을 그 눈으로 다시 차린다
  if (moodDirty) {                                            // 기분이 바뀌었다: 평소 얼굴이면 다시 그린다 (다른 얼굴이면 돌아올 때 반영)
    moodDirty = false;
    if (faceState == F_IDLE) faceAgain();
  }
  if (huhAt) {                                                // 못 알아들었다: 빠르게 두 번 깜빡인다 (0.4초 간격, 그동안만 프레임을 두 배로)
    if (!faceFrame && now - huhAt > 420) { faceFrame = true; eyes.blink(); }
    if (now - huhAt > 900) { huhAt = 0; eyes.setFramerate(12); }
  }
  if (faceState == F_IDLE && !talkOn) { if (now - faceSince > STANDBY_DARK_MS) faceDarken(true); }             // 대기: 감은 눈을 잠깐 보이고 끈다
  else if (faceState == F_IDLE && moodNow == M_SLEEP && !daijinNow() && now - faceSince > SLEEP_DARK_MS) faceDarken(true);
  if (faceDark) return;                                       // 꺼진 동안에는 그리지 않는다 (I2C 도 쉰다)
  if (faceState == F_THINK && daijinNow()) { drawDaijin(now); }
  else {
    unsigned long before = eyes.fpsTimer;
    eyes.update();                                            // 프레임 간격이 됐을 때만 그린다 (fpsTimer 가 바뀜)
    if (eyes.fpsTimer != before) {
      if (faceState == F_IDLE && talkOn && moodNow == M_LOW && !daijinNow())             // 가라앉은 기분: 수평으로 내려온 윗눈꺼풀이 눈의 위쪽 2/5 를 덮는다
        oled.fillRect(0, 0, 128 + FACE_LEFT, EYE_Y + EYE_H * 2 / 5, SSD1306_BLACK);
      oled.flush();
    }
  }
  if (faceState == F_THINK && now - faceSince > 90000) face(F_IDLE);      // 답이 영영 안 오면 원래 얼굴로
}
// 다이진이 일하는 동안: 눈과 같은 네모들이 같은 간격으로 한 줄을 이뤄 오른쪽으로 흘러간다 (로딩 표시처럼). 눈의 자리에서 시작한다.
// 화면에는 네모 둘과, 가장자리에 걸린 네모의 일부가 보인다. 15fps: 이 동안에는 재생하는 소리가 없다.
void drawDaijin(uint32_t now) {
  static uint32_t at = 0;
  if (now - at < 66u) return;
  at = now;
  const int pitch = EYE_W + EYE_GAP;
  int off = (int)(((now - faceSince) / 20) % pitch);            // 1초에 50점: 네모 하나의 자리를 1.2초에 건넌다
  oled.clearDisplay();
  for (int x = EYE_LX - 2 * pitch + off; x < 128 + FACE_LEFT; x += pitch) oled.fillRoundRect(x, EYE_Y, EYE_W, EYE_H, 2, SSD1306_WHITE);
  oled.flush();
}
void faceInit() {
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.beginTransmission(0x3C);
  if (Wire.endTransmission() != 0) { logf("OLED 없음 (얼굴 생략)\n"); return; }
  if (!oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) { logf("OLED 초기화 실패\n"); return; }
  hasFace = true; oled.setRotation(0);
  eyes.begin(128, FACE_H, 12); eyes.setSpacebetween(EYE_GAP);       // 라이브러리에는 얼굴 자리만 화면이라고 알려 준다
  faceState = F_ERROR;                                        // face() 가 "같은 상태"로 보고 건너뛰지 않게
  face(F_IDLE); eyes.open(); logf("OLED 얼굴 OK (RoboEyes)\n");
}

// ---------- 알림음 ----------
// 톤 버퍼 하나(50ms)를 같이 쓰고 무음은 플래시의 0 배열을 쓴다. 알림음마다 버퍼를 따로 두던 때보다 RAM 을 8KB 가까이 덜 쓴다
// (이 보드는 TLS 재접속에 힙이 빠듯하다: 아래 CAP_SZ 주석 참고).
// 주파수는 50ms 에 정수 주기가 들어가는 값(20Hz 의 배수)을 쓴다: 버퍼를 이어 붙일 때 틱 소리가 안 난다.
static int16_t toneBuf[800];
static const int16_t ZEROS[256] = {0};
void tone16(float hz, int amp, int ms) {
  for (int i = 0; i < 800; i++) toneBuf[i] = (int16_t)(amp * sinf(2 * PI * hz * i / 16000.f));
  for (int k = 0; k < ms / 50; k++) i2sSpk.write((uint8_t*)toneBuf, sizeof(toneBuf));
}
void hush(int ms) {                             // 무음 (팝 방지, 음 사이 간격)
  for (int n = ms * 16; n > 0; n -= 256) i2sSpk.write((uint8_t*)ZEROS, (n < 256 ? n : 256) * 2);
}
void chirp() {                                  // "띠링" = 준비 완료 (LTE에선 연결에 30초+ 걸려 소리로 알림)
  tone16(660.f, 6000, 100); tone16(980.f, 6000, 100); hush(16);
}
void cutChirp() {                               // "뚜-뚜" 낮게 두 번 = 최대 길이 자동컷. 이 소리 들리면 이미 전송됐으니 버튼 누르지 말 것
  for (int r = 0; r < 2; r++) { tone16(440.f, 5000, 100); hush(100); }
}
void softChirp(float hz, int ms) {              // 낮은 단음: 320Hz 짧게 = "답할 것 없음", 220Hz 길게 = 전송 실패
  tone16(hz, 4000, ms); hush(16);
}
void logf(const char* fmt, ...) {
  char b[160]; va_list a; va_start(a, fmt);
  vsnprintf(b, sizeof(b), fmt, a); va_end(a);
  Serial.print(b); Serial0.print(b);
}

// ---------- 재생: 링버퍼(지터 버퍼) — 0.4초 쌓이면 재생 시작 ----------
// 네트워크 도착 간격이 출렁여도 버퍼가 흡수해 끊김 없는 재생
#define RING_SZ  65536                          // 2초분
#define PREBUF   6400                           // 0.2초 차면 재생 시작 (ADPCM 8KB/s vs 회선 ~19KB/s라 여유; 0.75→0.4→0.2로 체감 지연 단축. 끊기면 12800 으로)
// 큰 소리 버퍼 둘(재생 64KB, 캡처 24KB)은 보조 메모리(PSRAM)에 둔다. 내부 RAM 은 TLS 와 와이파이가 쓴다:
// 정적 배열이던 때는 켜진 직후 힙이 31KB 였다 (2026-12-14). PSRAM 이 없거나 안 잡히면 예전처럼 내부 RAM 에서 잡는다.
static uint8_t *bigBuf(size_t n) {
  uint8_t *p = psramFound() ? (uint8_t*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
  if (!p) p = (uint8_t*)heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return p;
}
static uint8_t *ring = nullptr;                 // setup 맨 앞에서 잡는다 (bigBuf)
static volatile size_t rw = 0, rr = 0;          // 누적 write/read 바이트
static volatile bool gotLast = false;
// 계측: 수신 속도·언더런 진단용
static uint32_t rxT0 = 0, rxT1 = 0, underruns = 0, rxBytes = 0;
static bool inUnderrun = false;
inline size_t ringAvail() { return rw - rr; }
inline size_t ringFree()  { return RING_SZ - ringAvail(); }

void ringPlayChunk() {                          // 링에서 최대 CHUNK만큼 I2S로
  size_t n = ringAvail(); if (!n) return;
  if (n > CHUNK) n = CHUNK;
  size_t off = rr % RING_SZ, tail = RING_SZ - off;
  if (n <= tail) i2sSpk.write(ring + off, n);
  else { i2sSpk.write(ring + off, tail); i2sSpk.write(ring, n - tail); }
  rr += n;
}

// ---------- IMA ADPCM 디코더 (4bit → 16bit PCM, 4:1 압축) ----------
// EU 브로커 RTT 300ms × ESP32 TCP창 5.7KB = 최대 ~19KB/s → PCM(32KB/s) 불가, ADPCM(8KB/s) 여유
static const int16_t ADPCM_IDX[8] = {-1,-1,-1,-1,2,4,6,8};
static const int16_t ADPCM_STEP[89] = {
  7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
  73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,
  408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,
  1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,
  7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,
  22385,24623,27086,29794,32767};
static int32_t adPred = 0; static int adIdx = 0;

inline int16_t adpcmNibble(uint8_t c) {
  int step = ADPCM_STEP[adIdx];
  int vp = step >> 3;
  if (c & 4) vp += step;
  if (c & 2) vp += step >> 1;
  if (c & 1) vp += step >> 2;
  adPred += (c & 8) ? -vp : vp;
  if (adPred > 32767) adPred = 32767; else if (adPred < -32768) adPred = -32768;
  adIdx += ADPCM_IDX[c & 7];
  if (adIdx < 0) adIdx = 0; else if (adIdx > 88) adIdx = 88;
  return (int16_t)adPred;
}

// ---------- IMA ADPCM 인코더 (16bit PCM → 4bit, 업스트림용) ----------
// 업로드도 같은 물리 한계(TCP 송신버퍼 5.7KB × RTT 300ms ≈ 19KB/s)에 걸려
// 원본 PCM(32KB/s)은 실시간 전송 불가 → 4:1 압축(8KB/s)으로 해결. 브레인 AdpcmEnc와 동일 알고리즘.
static int32_t encPred = 0; static int encIdx = 0; static int encLo = -1;

inline uint8_t adpcmEncode(int16_t s) {
  int diff = s - encPred;
  uint8_t code = 0;
  if (diff < 0) { code = 8; diff = -diff; }
  int step = ADPCM_STEP[encIdx];
  if (diff >= step)      { code |= 4; diff -= step; }
  if (diff >= step >> 1) { code |= 2; diff -= step >> 1; }
  if (diff >= step >> 2) { code |= 1; }
  int vp = step >> 3;
  if (code & 4) vp += step;
  if (code & 2) vp += step >> 1;
  if (code & 1) vp += step >> 2;
  encPred += (code & 8) ? -vp : vp;
  if (encPred > 32767) encPred = 32767; else if (encPred < -32768) encPred = -32768;
  encIdx += ADPCM_IDX[code & 7];
  if (encIdx < 0) encIdx = 0; else if (encIdx > 88) encIdx = 88;
  return code;
}

void ringPush16(int16_t s) {
  while (ringFree() < 2) ringPlayChunk();       // 가득 차면 재생으로 비움 (블로킹=실시간)
  size_t off = rw % RING_SZ;
  ring[off] = s & 0xFF; ring[(off + 1) % RING_SZ] = (s >> 8) & 0xFF;
  rw += 2;
}

static volatile bool capturing = false;          // 마이크가 열려 있나 (captureTask). 녹음 루프와 아래 수신 콜백이 같이 본다

// ---------- 대화 모드 ----------
// 깨어서 버튼 없이 주고받는 상태. 꺼져 있으면 대기(잠)다. 사람이 켜고 끈다: BOOT 을 짧게 누르거나, 말로("대화 끝": 브레인이 daijin/cmd 에
// talk:on|off 를 보낸다). 켜져 있는 동안 평소 LED 가 초록 대신 보라색이고 status 의 talk 로 보인다.
// 꺼진 것(대기)이 기본이다 (2026-12-22, 사람의 결정). 켜지면 늘 대기로 시작한다. 12-10 부터 12-22 까지는 켜진 것이 기본이었다.
// 동작: 한가할 때(재생도, 답 기다리기도 아닐 때) 마이크를 열어 0.75초 링에 덮어쓰며 듣기만 한다. 이 동안의 소리는 기기 밖으로 나가지 않는다.
//   말소리가 EAR_SPEECH_MS 이어지면 그 직전 0.5초부터 클립으로 보낸다 (flags bit2). 말 끝은 TALK_SILENCE_MS 로 짧게 본다:
//   버튼 녹음의 1.5초는 주고받기엔 길다. 답이 재생되는 동안과 그 뒤 EAR_HOLD_MS 는 귀를 닫는다 (자기 목소리를 다시 듣지 않게).
//   그래서 말로는 끼어들 수 없다: 다이진이 말하는 중에 탭하면 그 말을 끊고 바로 듣는다.
//   스스로 켜지거나 꺼지지 않는다. 평소는 대기(듣지 않는다)이고 사람이 버튼을 짧게 눌러 깨우고 재운다 (2026-12-22: 늘 듣던 동안
//   방의 소리가 하루 200~280개 클립이 됐다). 깨어 있는 표시는 보라색 LED 와 켜진 눈이다.
bool talkOn = false;                             // 깨어서 버튼 없이 듣는 중인가. 켜지면 늘 대기(false)로 시작한다: 평소가 대기다 (2026-12-22)
static volatile bool earClip = false;            // 지금 녹음은 대화 모드가 스스로 들은 것 (말 끝을 짧게 본다)
int rxClip = -1;                                 // 받고 있는(재생 중인) 클립 id: 탭으로 끊을 때 남은 청크를 버리려고
static volatile bool earWait = false;            // 귀를 열고 말소리를 기다리는 중 (아직 보내지 않는다)
static volatile bool earHeard = false;           // 말소리를 들었다: loop 가 전송을 시작한다
static volatile bool capAlive = false;           // captureTask 가 살아 있다
static volatile size_t recBase = 0;              // 이 녹음이 시작된 capW 위치 (대화 모드에선 말 직전, 버튼 녹음에선 0)
uint32_t earHoldUntil = 0, awaitingSince = 0;    // 귀를 다시 열어도 되는 시각 · 답을 기다리기 시작한 시각 (0 = 기다리지 않음)
bool lastClipEar = false;                        // 마지막으로 보낸 클립이 대화 모드로 들은 것인가 ("답할 것 없음"에 소리를 내지 않으려고)
const uint32_t EAR_SPEECH_MS = 400;              // 이만큼 말소리가 이어져야 듣기 시작한다 (문 닫는 소리, 기침은 넘긴다)
const uint32_t EAR_HOLD_MS = 600;
#ifndef TALK_SILENCE_MS
#define TALK_SILENCE_MS 800                      // 대화 모드의 말 끝 (생각하다 쉬는 틈에 잘리면 늘릴 것: 실측 쉼은 최대 1.4초였다)
#endif
#define LED_EARS led(6,0,10)                     // 은은한 보라 = 깨어서 듣는 중
static int droppingClip = -1;                    // 녹음 중에 시작해서 버리는 중인 재생 클립의 id (-1 = 없음)

void onMqtt(char* topic, byte* payload, unsigned int len) {
  if (strcmp(topic, T_MOOD) == 0) {                            // {"face":"happy",...}: face 값만 본다. 모르는 값이면 평온
    char b[96]; unsigned n = len < sizeof(b) - 1 ? len : sizeof(b) - 1; memcpy(b, payload, n); b[n] = 0;
    Mood m = strstr(b, "\"happy\"") ? M_HAPPY : strstr(b, "\"low\"") ? M_LOW : strstr(b, "\"tired\"") ? M_TIRED : strstr(b, "\"sleep\"") ? M_SLEEP : M_CALM;
    if (m != moodNow) { moodNow = m; moodDirty = true; }
    return;
  }
  if (strcmp(topic, T_CMD) == 0 && len >= 4 && memcmp(payload, "who:", 4) == 0) {       // who:daijin | who:aster (이번 한마디의 눈 모양)
    daijinAt = (len == 10 && memcmp(payload + 4, "daijin", 6) == 0) ? (millis() | 1) : 0;
    mindDirty = true;
    return;
  }
  if (strcmp(topic, T_CMD) == 0 && len >= 5 && memcmp(payload, "mind:", 5) == 0) {      // mind:daijin | mind:aster (누구의 차례인가. 다음 소식까지 간다)
    bool was = turnDaijin;
    turnDaijin = !(len == 10 && memcmp(payload + 5, "aster", 5) == 0);   // 모르는 값이면 기본(비서)
    if (was != turnDaijin) mindDirty = true;                      // 같은 차례를 다시 알려 온 것이면 얼굴을 건드리지 않는다
    return;
  }
  if (strcmp(topic, T_CMD) == 0) { pendingCmd = ""; for (unsigned i = 0; i < len; i++) pendingCmd += (char)payload[i]; return; }
  if (strcmp(topic, T_AUDIO_OUT) != 0 || len < HDR) return;      // len == HDR: 페이로드 없는 청크 ("답할 것 없음" 신호)
  // 녹음 중에 온 말(능동 발화·say)은 클립 통째로 버린다. 받으면 링이 차는 순간 스피커로 나가 마이크에 다시 녹음됐다 (2026-11-01 리뷰).
  // 클립 중간부터 받으면 ADPCM 상태가 어긋나니, 버리기 시작한 클립은 마지막 청크까지 버린다.
  if (capturing && !earWait && droppingClip != payload[0]) { droppingClip = payload[0]; logf("녹음 중 → 재생 클립 %u 버림\n", payload[0]); }
  if (droppingClip == payload[0]) { if (payload[3] & 1) droppingClip = -1; return; }
  size_t n = len - HDR;
  if (payload[1] == 0 && payload[2] == 0) {     // seq 0 = 새 클립
    rxClip = payload[0];
    WiFi.setSleep(false);                       // 재생 세션 → 풀속도
    rw = rr = 0; gotLast = false; playing = false;
    adPred = 0; adIdx = 0;                      // ADPCM 상태 리셋 (브레인 인코더와 동기)
    rxT0 = millis(); underruns = 0; inUnderrun = false; rxBytes = 0;
  }
  rxBytes += n;
  if (payload[3] & 2) {                         // bit1 = ADPCM: 바이트당 니블 2개 디코드
    for (size_t i = 0; i < n; i++) {
      ringPush16(adpcmNibble(payload[HDR + i] & 0x0F));
      ringPush16(adpcmNibble(payload[HDR + i] >> 4));
    }
  } else {                                      // 비압축 PCM (구형 호환)
    for (size_t i = 0; i + 1 < n; i += 2)
      ringPush16((int16_t)(payload[HDR + i] | (payload[HDR + i + 1] << 8)));
  }
  if (payload[3] & 1) {
    gotLast = true;
    rxT1 = millis();
    uint32_t ms = rxT1 - rxT0;
    logf("수신 %uB(압축) / %ums = %uB/s (필요 8000B/s)\n",
         (unsigned)rxBytes, ms, ms ? (unsigned)(rxBytes * 1000UL / ms) : 0);
  }
}

// ---------- 녹음(탭-토글): BOOT 한 번 = 시작, 한 번 더 = 종료·전송 ----------
// 고정 4초의 문제(말 시작 전 낭비·끝 잘림 → STT 오인식) 해결. 최소 1초, 최대 20초 자동컷 (REC_MIN_B / REC_MAX_B).
//
// 캡처 태스크 분리 (2026-08-16): I2SClass의 DMA 버퍼는 6×240프레임 ≈ 90ms 고정이라,
// 같은 루프에서 TLS 발행(수십~수백 ms 블로킹)을 하면 그동안의 샘플이 유실됐다
// (증상: 음절 사이가 뚝뚝 잘림 → STT 오인식). 캡처는 전용 태스크가 쉬지 않고
// DMA를 비워 0.75초 링에 쌓고, 메인은 링에서 꺼내 발행만 한다. 재생 지터 버퍼와 대칭.
#define CAP_SZ 24576                                 // 캡처 링 0.75초분 — 내부 RAM 에 있던 때 48KB는 TLS 재핸드셰이크 힙(~45KB)을 고갈시켜 재접속 불능(rc=-2)
static uint8_t *capRing = nullptr;                   // setup 맨 앞에서 잡는다 (bigBuf)
static volatile size_t capW = 0, capR = 0;           // 누적 쓰기/읽기 (SPSC)
static volatile uint32_t capDrops = 0;
inline size_t capAvail() { return capW - capR; }

// 녹음을 끝내는 판정은 캡처 태스크가 한다 (2026-10-03).
// 예전엔 전송 루프가 청크 사이사이에 버튼을 읽었는데, 전송이 네트워크에 막혀 있는 동안의 짧은 탭을 놓쳤다
// (증상: 종료 탭을 했는데도 12초 자동컷까지 녹음 → 긴 무음이 붙어 STT 가 문장 끝을 흘림).
// 캡처 태스크는 전송과 상관없이 32ms 마다 돌고, 그보다 짧은 눌림은 인터럽트가 잡아 둔다.
const size_t REC_MIN_B = SR * 1 * 2;                 // 최소 1초: 그 전의 눌림(시작 탭의 떨림 포함)은 버린다
#ifndef REC_MAX_S
#define REC_MAX_S 20                                 // 12초였다: 보정용 대화 녹음 10개 중 2개가 12초에 닿았고 하나는 말 도중에 잘렸다
#endif
const size_t REC_MAX_B = SR * REC_MAX_S * 2;         // 최대 길이 자동컷 (PCM 바이트). 녹음은 흘려보내므로 RAM 과 상관없다
static volatile bool btnEdge = false;                // BOOT 이 눌리는 순간 인터럽트가 세운다
static volatile bool stopTap = false;                // 녹음이 탭으로 끝났다
void IRAM_ATTR onBtnDown() { btnEdge = true; }

// ---------- 발화 끝 자동 감지 (에너지 VAD) ----------
// "말이 끝나고 탭하기까지의 공백"을 없앤다. 캡처 태스크가 32ms 블록마다 RMS 를 재고 바닥 소음을 따라간다.
// 말소리 블록(바닥의 4배이자 VAD_ON_MIN 이상)이 누적 300ms 를 넘긴 뒤, 연속으로 VAD_SILENCE_MS 동안 조용하면
// (바닥의 2.5배이자 VAD_OFF_MIN 아래) 녹음을 끝낸다. 최소 1초·최대 길이·탭 종료는 그대로, -DVAD_AUTO_STOP=0 으로 끈다.
//
// 실기 보정 (탭으로 끝낸 실제 대화 녹음 10개를 voice/vad_lab.py 로 다시 돌려 봄, vad1 → vad2):
//   예전 설정(0.7초, 문턱 400/240)은 10개 중 7개를 말 도중에 끊었다. 원인 셋:
//   - 생각하며 쉬는 틈이 0.7초보다 길다: 말 도중 0.5초 넘는 쉼이 20번, 1초 넘는 쉼이 4번 (가장 긴 것 1.4초, "그렇지. … 왜냐하면").
//   - 이 마이크 거리에서 말소리는 블록 RMS 100~1700, 쉼은 10~60 이다. 문턱 바닥값 400/240 은 작은 말끝을 침묵으로 셌다.
//   - 바닥이 "말소리 문턱 아래인 블록"에서 올라가서, 길게 말하는 동안 작은 말소리에 끌려 44 → 124 까지 올랐다
//     (그러면 문턱도 따라 올라 보통 크기의 말까지 말로 안 세었다). 이제는 무음 문턱 아래인 블록에서만 올라간다.
//   새 설정(1.5초, 150/80, 연속 무음, 조용한 블록에서만 바닥 갱신)은 같은 녹음에서 말 도중 끊김 0개, 말이 끝나고 1.5초 뒤에 끝낸다.
//   더 빨리 끝내고 싶으면 예전처럼 탭하면 된다. 문턱이 낮아진 만큼 시끄러운 곳(조용할 때도 RMS 80 을 자주 넘는 곳)에선
//   무음이 이어지지 않아 알아서 안 끝날 수 있다: 그땐 탭, 아니면 최대 길이에서 끝난다.
//   문턱을 바꿀 땐 vad_lab.py 의 변형에 먼저 넣어 녹음으로 확인한다 (이 방의 조용한 블록: 중앙 26, 99% 71).
#ifndef VAD_AUTO_STOP
#define VAD_AUTO_STOP 1
#endif
#ifndef VAD_SILENCE_MS
#define VAD_SILENCE_MS 1500
#endif
const uint32_t VAD_SPEECH_MS = 300;
const float    VAD_ON_MIN    = 150.f;                // 이보다 조용한 블록은 말소리로 보지 않는다 (x2 게인 기준)
const float    VAD_OFF_MIN   = 80.f;                 // 이보다 조용해야 무음으로 센다
static volatile bool stopVad = false;                // 녹음이 무음 감지로 끝났다
static uint32_t vadSpeechMs = 0, vadSilenceMs = 0;
static float vadFloor = 0; static int vadPeak = 0;

void vadReset() { stopVad = false; vadSpeechMs = vadSilenceMs = 0; vadFloor = 0; vadPeak = 0; }
void vadBlock(float rms, uint32_t ms) {
  float onTh  = fmaxf(VAD_ON_MIN, vadFloor * 4.f);
  float offTh = fmaxf(VAD_OFF_MIN, vadFloor * 2.5f);
  if (vadFloor <= 0.f || rms < vadFloor) vadFloor = rms;                 // 바닥은 바로 내려가고
  else if (rms < offTh) vadFloor += (rms - vadFloor) * 0.05f;            // 조용한 블록에서만 천천히 올라간다
  if (rms > onTh) { vadSpeechMs += ms; vadSilenceMs = 0; if (rms > vadPeak) vadPeak = (int)rms; }
  else if (rms < offTh) vadSilenceMs += ms;
  else vadSilenceMs = 0;                                                 // 작은 말소리·숨: 쉼이 아니다 (연속된 무음만 센다)
}

void captureTask(void*) {
  static int32_t raw[512];
  while (capturing) {
    size_t nb = i2sMic.readBytes((char*)raw, sizeof(raw));
    size_t n = nb / 4; double sumsq = 0;
    for (size_t i = 0; i < n; i++) {
      int32_t v = raw[i] >> 15;                      // x2 게인 (클리핑 방지)
      if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
      int16_t s = (int16_t)v;
      sumsq += (double)s * s;
      if (earWait && CAP_SZ - capAvail() < 2) capR += 2;   // 듣기만 하는 중: 가장 오래된 소리를 버리며 덮어쓴다
      if (CAP_SZ - capAvail() >= 2) {
        size_t off = capW % CAP_SZ;
        capRing[off] = s & 0xFF; capRing[(off + 1) % CAP_SZ] = (s >> 8) & 0xFF;
        capW += 2;
      } else capDrops++;                             // 링 포화 (발행이 0.75초 이상 정체)
    }
    if (n) vadBlock(sqrtf((float)(sumsq / n)), (uint32_t)(n * 1000 / SR));
    if (earWait) {                                   // 대화 모드: 말소리를 기다린다
      if (vadSilenceMs >= 500) { vadSpeechMs = 0; vadPeak = 0; }   // 띄엄띄엄한 소리는 말이 아니다
      if (vadSpeechMs >= EAR_SPEECH_MS) {
        if (capAvail() > (size_t)SR) capR = capW - SR;            // 말 직전 0.5초만 남긴다: 링에 전송이 따라붙을 틈을 둔다
        recBase = capR; vadSilenceMs = 0; btnEdge = false; earClip = true; earHeard = true; earWait = false;
      }
      continue;
    }
    if (capW - recBase < REC_MIN_B) btnEdge = false;
    else if (btnEdge || digitalRead(BTN) == LOW) { stopTap = true; capturing = false; }   // 종료 탭
#if VAD_AUTO_STOP
    else if (vadSpeechMs >= VAD_SPEECH_MS && vadSilenceMs >= (uint32_t)(earClip ? TALK_SILENCE_MS : VAD_SILENCE_MS)) { stopVad = true; capturing = false; }   // 말 끝
#endif
    if (capW - recBase >= REC_MAX_B) capturing = false;                                   // 자동컷
  }
  capAlive = false;
  vTaskDelete(NULL);
}

bool capStart(bool ear) {                                      // 캡처 태스크를 띄운다. ear 면 듣기만 하며 말소리를 기다린다
  capW = capR = 0; recBase = 0; capDrops = 0; stopTap = false; btnEdge = false; vadReset();
  earHeard = false; earClip = false; earWait = ear; capturing = true; capAlive = true;
  if (xTaskCreatePinnedToCore(captureTask, "cap", 4096, NULL, 10, NULL, 0) == pdPASS) return true;   // PSRAM 없이 돌 때는 힙이 30KB 대라 4KB 스택이 안 잡힐 수 있다
  capturing = false; capAlive = false; earWait = false;        // 그대로 두면 전송 루프가 캡처를 영영 기다린다 (mqtt.loop 도 안 돈다)
  logf("캡처 태스크 생성 실패 (힙 %u)\n", (unsigned)ESP.getFreeHeap());
  return false;
}
void earClose() {                                              // 듣기만 하던 귀를 닫는다 (보낸 것은 없다)
  if (!capAlive) return;
  capturing = false;
  for (int i = 0; i < 100 && capAlive; i++) delay(5);          // 태스크는 32ms 블록마다 capturing 을 본다
  earWait = false; earHeard = false;
}
bool busyNow() { return playing || gotLast || ringAvail() > 0 || awaitingSince; }
void idleLed() { if (talkOn) LED_EARS; else LED_IDLE; }
void talkSet(bool on, const char* how) {
  earClose();
  talkOn = on;
  logf("%s (%s)\n", on ? "깨어남: 버튼 없이 듣는다" : "대기: 듣지 않는다", how);
  if (on) { tone16(660.f, 5000, 90); hush(40); tone16(880.f, 5000, 120); }     // 올라가는 두 음 = 켬
  else    { tone16(880.f, 5000, 90); hush(40); tone16(660.f, 5000, 120); }     // 내려가는 두 음 = 끔
  hush(32);
  idleLed(); statusDue = true; earHoldUntil = millis() + EAR_HOLD_MS;
  if (hasFace) { faceState = F_ERROR; face(F_IDLE); }          // 깨어나면 화면이 켜지고 눈을 뜬다. 대기로 가면 눈을 감고 곧 꺼진다
}

void recordAndPublish(bool ear) {                      // ear: 대화 모드가 말소리를 들었다 (캡처는 이미 돌고 있다)
  if (!ear) {
    while (digitalRead(BTN) == LOW) delay(10);                 // 시작 탭에서 손 뗄 때까지
    delay(80);                                                 // 디바운스
  }
  WiFi.setSleep(false);                                        // 오디오 세션 시작 → 풀속도
  led(0,40,0);                                                 // 초록 = 녹음 중 (말하세요)
  face(F_LISTEN);
  logf("녹음+전송 시작 (clip %u, %s)\n", clipId, ear ? "대화 모드" : "탭-토글");
  const size_t CHUNK_UP = 2048;                                // ADPCM 청크 (=4096샘플=256ms)
  static uint8_t msg[HDR + CHUNK];
  encPred = 0; encIdx = 0; encLo = -1;                         // 인코더 리셋 (브레인 디코더와 동기)
  if (!ear && !capStart(false)) {
    logf("→ 이번 녹음 취소\n");
    led(40,0,0); softChirp(220.f, 300); idleLed(); face(F_IDLE); WiFi.setSleep(true);
    return;
  }
  lastClipEar = ear;
  size_t fill = 0; uint16_t seq = 0;
  bool lastSent = false, shown = false;
  uint16_t sendFails = 0;
  while (!lastSent) {
    if (!capturing && !shown) {                                // 캡처가 끝났다(탭 또는 자동컷): 바로 표시해서 탭이 먹혔음을 알린다
      shown = true; led(40,40,0); face(F_UPLOAD);              // 노랑 = 남은 청크 전송 중
    }
    faceTick();                                                // 녹음은 길어야 20초: 그동안도 눈은 깜빡인다
    if (capAvail() < 2 && capturing) { delay(5); continue; }   // 캡처 대기
    while (capAvail() >= 2 && fill < CHUNK_UP) {               // PCM 2바이트 → ADPCM 니블
      size_t off = capR % CAP_SZ;
      int16_t s = (int16_t)(capRing[off] | (capRing[(off + 1) % CAP_SZ] << 8));
      capR += 2;
      uint8_t code = adpcmEncode(s);
      if (encLo < 0) encLo = code;
      else { msg[HDR + fill++] = encLo | (code << 4); encLo = -1; }
    }
    bool last = (!capturing && capAvail() < 2);                // 링까지 다 비움 = 마지막
    if (last && encLo >= 0) { msg[HDR + fill++] = (uint8_t)encLo; encLo = -1; }  // 홀수 니블
    if (fill == CHUNK_UP || last) {
      msg[0] = clipId; msg[1] = seq >> 8; msg[2] = seq & 0xFF;
      msg[3] = (last ? 1 : 0) | 2 | (ear ? 4 : 0);             // bit1 = ADPCM, bit2 = 대화 모드로 들은 클립
      if (!mqtt.publish(T_AUDIO_IN, msg, HDR + fill)) { sendFails++; logf("청크 %u 발행 실패\n", seq); }
      mqtt.loop();
      seq++; fill = 0;
      lastSent = last;
    }
  }
  bool autoCut = !stopTap && !stopVad;                         // 탭도 무음 감지도 아니면 최대 길이에 걸린 것
  led(40,40,0);                                                // 노랑 = 전송 마무리
  face(F_UPLOAD);
  if (capDrops) logf("경고: 캡처 링 포화로 %u 샘플 유실\n", (unsigned)capDrops);
  logf("전송 완료: %u 청크 (%.1f초, %s) · 말 %ums · 바닥 %.0f · 최고 %d\n", seq, ((capW - recBase) / 2) / (float)SR,
       stopTap ? "탭으로 종료" : (stopVad ? "무음 감지" : "자동컷"), (unsigned)vadSpeechMs, vadFloor, vadPeak);
  clipId++;
  if (stopVad && ear) {
    // 대화 모드: 확인음도 쿨다운도 없다. 버튼을 누를 일이 없고, 말할 때마다 삑 소리가 나면 대화가 아니다
  } else if (stopVad) {
    // 무음 감지로 끝났으면 사용자가 습관처럼 "종료" 탭을 할 수 있다. 짧은 확인음을 내고,
    // 자동컷과 같은 방식으로 버튼이 1.5초 떼어져 있을 때까지 새 녹음을 받지 않는다.
    softChirp(660.f, 100);
    uint32_t quiet = millis();
    while (millis() - quiet < 1500) { if (digitalRead(BTN) == LOW) quiet = millis(); faceTick(); delay(10); }
  } else if (autoCut) {
    // 자동컷: 사용자는 아직 말하는 중이라 곧 "종료" 탭을 누른다. 그 탭이 새 녹음 시작으로 읽히면
    // 스피커 소리까지 10초 더 녹음돼 헛명령이 된다(2026-09-15 실측: 클립 3·4, 5·6, 8·9 쌍).
    // → 알림음 내고, 버튼이 1.5초 동안 계속 떼어져 있을 때까지 새 녹음을 받지 않는다.
    cutChirp();
    uint32_t quiet = millis();
    while (millis() - quiet < 1500) { if (digitalRead(BTN) == LOW) quiet = millis(); faceTick(); delay(10); }
    logf("자동컷 → 1.5초 쿨다운 통과\n");
  } else {
    while (digitalRead(BTN) == LOW) delay(10);                 // 종료 탭 손 뗄 때까지
    delay(120);                                                // 디바운스 (재시작 방지)
  }
  idleLed();
  if (sendFails) {                                             // 녹음 도중 연결이 끊겼다: 브레인은 이 클립을 못 받았으니 답을 기다리지 않는다
    logf("전송 실패 %u 청크 → 답을 기다리지 않음\n", sendFails);
    softChirp(220.f, 300);
    face(F_IDLE);
    WiFi.setSleep(true);
  } else {
    face(F_THINK);                                             // 답이 올 때까지 생각하는 얼굴
    awaitingSince = millis() | 1;                              // 답(또는 "답할 것 없음")이 올 때까지 귀를 다시 열지 않는다
  }
}

// ---------- 연결 ----------
// 한 번 시도하고 돌아온다. 실패하면 3초 뒤 loop() 가 다시 부른다.
// 예전엔 여기서 붙을 때까지 돌았는데, 그 안에서는 WiFi 를 다시 찾지 않아서 망을 옮기면(집 ↔ 핫스팟) 그대로 갇혔다.
// LWT: 전원이 뽑히거나 망이 끊기면 브로커가 status 에 offline 을 retained 로 남긴다 (홈 노드와 같은 방식).
const char* WILL_OFFLINE = "{\"online\":false}";
bool mqttTry() {
  static uint32_t lastTry = 0;
  if (mqtt.connected()) return true;
  if (lastTry && millis() - lastTry < 3000) return false;
  lastTry = millis();
  led(30,0,30);                                                // 보라 = MQTT 연결 중
  if (broker.choose()) logf("우체국 바꿈 → %s\n", broker.name());
  String cid = "daijin-dev-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = mqtt.connect(cid.c_str(), broker.user(), broker.pass(), T_STATUS, 1, true, WILL_OFFLINE);
  ok = broker.result(ok);
  if (ok) {
    mqtt.subscribe(T_AUDIO_OUT, 0);     // QoS0: ACK 게이팅 없이 TCP 스트리밍
    mqtt.subscribe(T_CMD, 1);
    mqtt.subscribe(T_MOOD, 1);          // retained: 붙자마자 지금의 기분이 온다
    logf("MQTT 연결 OK (%s)\n", broker.name());
    statusDue = true;                   // 접속 즉시 online 상태를 올려 LWT 의 offline 을 덮는다
    otaConfirm(!broker.onLocal);        // 새 펌웨어면 이제 "정상"으로 표시 (못 붙으면 otaWatch 가 되돌린다)
    if (otaResult.length()) { logf("%s\n", otaResult.c_str()); mqtt.publish(T_STATE_OTA, otaResult.c_str(), true); otaResult = ""; }
    led(0,30,0); delay(200); idleLed();
    return true;
  }
  logf("MQTT 실패 rc=%d, 3초 후 재시도\n", mqtt.state());
  return false;
}

// 시계가 맞아야 인증서를 검증할 수 있다. NTP → HTTP Date 순으로 시도 (tls_time.h).
// 집 우체국이 설정돼 있으면 시각을 못 얻어도 기다리지 않는다: 인터넷이 끊긴 것이니 집 우체국으로 간다 (broker_choice.h).
void setupTls() {
  if (syncClock()) { broker.begin(tls, mqtt, true); logf("TLS: CA 검증 모드 (시각: %s)\n", clockSource); return; }
  if (broker.enabled()) { broker.begin(tls, mqtt, false); logf("TLS: 시각 동기 실패 → 집 우체국으로 시작 (5분마다 클라우드 재시도)\n"); return; }
  broker.begin(tls, mqtt, false);
#if ALLOW_INSECURE_TLS
  tls.setInsecure(); logf("TLS: 시각 동기 실패 → 검증 없이 접속 (ALLOW_INSECURE_TLS=1)\n");
#else
  logf("TLS: 시각 동기 실패 → 검증을 끄지 않고 계속 시도\n");
  while (!syncClock(4000)) {                                   // 빨강 깜빡 = 시각을 못 얻는 중 (인터넷이 안 되는 망)
    led(40,0,0); delay(300); led(0,0,0); delay(700);
    if (WiFi.status() != WL_CONNECTED) wifiMulti.run();
    otaWatch();                                                // setup 에서 갇혀도 새 펌웨어는 되돌아갈 수 있게
  }
  tls.setCACert(ISRG_ROOT_X1); logf("TLS: CA 검증 모드 (시각: %s)\n", clockSource);
#endif
}

void setup() {
  Serial.begin(115200); Serial0.begin(115200);
  ring = bigBuf(RING_SZ); capRing = bigBuf(CAP_SZ);          // 힙이 조각나기 전에 먼저 잡는다
  if (!ring || !capRing) { logf("소리 버퍼를 못 잡았다 (힙 %u) → 재부팅\n", (unsigned)ESP.getFreeHeap()); delay(1000); ESP.restart(); }
  logf("PSRAM %u KB, 내부 힙 %u\n", (unsigned)(ESP.getPsramSize() / 1024), (unsigned)ESP.getFreeHeap());
  pinMode(BTN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BTN), onBtnDown, FALLING);   // 녹음 종료 탭을 놓치지 않게 (captureTask 가 읽는다)
  led(20,20,20);
  faceInit();                                    // OLED 있으면 얼굴, 없으면 조용히 생략

  // WIFI_ONLY=1(집)|2(핫스팟) 빌드 플래그로 한 망만 등록 가능. 촬영 때 메인은 집 와이파이에 고정해야
  // 노드들과 다른 망이 된다 (2026-09-15 실측: 플래그 없이는 신호 센 핫스팟에 붙어 dev1과 같은 망이 됨).
#if !defined(WIFI_ONLY) || WIFI_ONLY == 1
  wifiMulti.addAP(WIFI_SSID, WIFI_PASS);      // 집
#endif
#if !defined(WIFI_ONLY) || WIFI_ONLY == 2
  wifiMulti.addAP(WIFI_SSID2, WIFI_PASS2);    // 아이폰 핫스팟 (집 밖)
#endif
  while (wifiMulti.run() != WL_CONNECTED) { led(0,0,20); delay(150); led(0,0,0); delay(150); otaWatch(); }
  // 스마트 절전: 평소 ON(발열·배터리 절약), 녹음·재생 순간에만 OFF (절전시 수신 ~12KB/s로 제한됨)
  WiFi.setSleep(true);
  logf("WiFi OK %s (%s)\n", WiFi.localIP().toString().c_str(), WiFi.SSID().c_str());

  setupTls();                                    // 우체국(클라우드/집)도 여기서 정해진다

  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(HDR + CHUNK + 128);                       // 수신 청크 수용
  mqtt.setKeepAlive(60); mqtt.setSocketTimeout(30);

  // 마이크: 32비트 프레임 필수 (INMP441)
  i2sMic.setPins(MIC_SCK, MIC_WS, -1, MIC_SD, -1);
  if (!i2sMic.begin(I2S_MODE_STD, SR, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    logf("마이크 I2S 실패\n"); led(40,0,0); face(F_ERROR); while(1) delay(1000);
  }
  // 스피커: 16비트 TX
  i2sSpk.setPins(SPK_BCK, SPK_LRC, SPK_DIN, -1, -1);
  if (!i2sSpk.begin(I2S_MODE_STD, SR, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
    logf("스피커 I2S 실패\n"); led(40,0,0); face(F_ERROR); while(1) delay(1000);
  }

  while (!mqttTry()) { delay(200); if (WiFi.status() != WL_CONNECTED) wifiMulti.run(); otaWatch(); }
  chirp();                                       // 준비 완료 알림음
  idleLed();
  logf("daijin v3(QoS0+계측) 준비 완료 — BOOT 누르고 말하세요\n");
}

// 60초마다(그리고 접속 직후) 자기 상태(칩온도·WiFi·업타임) retained 발행 — 브레인이 status.sh로 읽음.
// online 과 ts(epoch)를 같이 실어서, 꺼진 뒤에 남은 값이 현재 상태처럼 읽히지 않게 한다 (꺼지면 LWT 가 offline 으로 덮는다).
void publishStatus() {
  static uint32_t last = 0;
  if (!statusDue && millis() - last < 60000 && last != 0) return;
  statusDue = false;
  last = millis();
  char js[320];
  snprintf(js, sizeof(js),
    "{\"online\":true,\"ts\":%ld,\"temp_c\":%.1f,\"ssid\":\"%s\",\"rssi\":%d,\"uptime_s\":%lu,\"heap\":%u,\"heap_min\":%u,\"psram_kb\":%u,\"broker\":\"%s\",\"fw\":\"%s\",\"talk\":%s}",
    (long)time(nullptr), temperatureRead(), WiFi.SSID().c_str(), WiFi.RSSI(),
    (unsigned long)(millis()/1000), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)(ESP.getPsramSize() / 1024), broker.name(), FW_VERSION, talkOn ? "true" : "false");
  mqtt.publish(T_STATUS, (const uint8_t*)js, strlen(js), true);   // retained
}

void loop() {
  if (capAlive && earWait && (WiFi.status() != WL_CONNECTED || !mqtt.connected())) earClose();   // 재접속의 TLS 에 힙을 비워 준다
  otaWatch();                                   // 새 펌웨어가 우체국에 못 붙고 있으면 여기서 되돌린다 (연결 실패로 일찍 돌아가는 바퀴에서도)
  if (WiFi.status() != WL_CONNECTED) {        // 망 이동(집↔핫스팟) 시 재접속: 아는 망 중 잡히는 곳으로
    led(0,0,20);
    if (wifiMulti.run() != WL_CONNECTED) { faceTick(); delay(300); return; }
    WiFi.setSleep(true); idleLed();
    logf("WiFi 재접속 %s\n", WiFi.SSID().c_str());
  }
  if (!mqttTry()) { faceTick(); delay(50); return; }   // 브로커가 안 붙으면 이번 바퀴는 여기까지 (WiFi 확인부터 다시)
  mqtt.loop();
  publishStatus();
  faceTick();
  if (broker.dueForCloud() && !playing && !gotLast && ringAvail() == 0) {   // 집 우체국에 5분 있었다: 한가할 때 끊고 다시 고른다
    logf("집 우체국 5분 → 클라우드 다시 시도\n");
    mqtt.disconnect();
    return;
  }
  if (pendingCmd.length() && !playing) {                         // 지금은 ota 만: 재생 중이 아닐 때, loop 에서
    String c = pendingCmd; pendingCmd = "";
    String why;
    if (c == "talk:on" || c == "talk:off") {                     // 말로 켜고 끈다 (브레인이 사람 말을 듣고 보낸다)
      if ((c == "talk:on") != talkOn) talkSet(c == "talk:on", "명령");
    } else if (c.startsWith("ota:") && !otaAccepts(c, !broker.onLocal, &why)) {
      logf("OTA 거절: %s\n", why.c_str()); mqtt.publish(T_STATE_OTA, why.c_str(), true);   // MQTT 를 끊기 전에 거절
    } else if (c.startsWith("ota:")) {
      logf("OTA 시작: %s\n", c.c_str());
      earClose();
      mqtt.publish(T_STATE_OTA, "ota:start", true); mqtt.loop(); delay(100);
      face(F_UPLOAD); led(40,40,0);
      mqtt.disconnect(); tls.stop(); WiFi.setSleep(false);       // MQTT 의 TLS 를 비워야 두 번째 TLS 가 들어간다 (힙 30KB 대)
      otaCommand(c, ISRG_ROOT_X1, !broker.onLocal);              // 성공하면 여기서 재부팅
      logf("%s\n", otaResult.c_str()); led(40,0,0); face(F_ERROR); delay(1500); face(F_IDLE); idleLed();
    }
  }

  // 재생 상태 머신: 프리버퍼 차거나 마지막 청크 오면 시작, 다 비우면 종료
  if (!playing && (ringAvail() >= PREBUF || (gotLast && ringAvail() > 0))) {
    playing = true; led(0,30,30);               // 청록 = 재생
    face(F_SPEAK);
    awaitingSince = 0;
  }
  if (playing) {
    if (ringAvail() == 0 && !gotLast) {         // 버퍼 고갈 = 언더런 (끊김 지점)
      if (!inUnderrun) { inUnderrun = true; underruns++; }
    } else inUnderrun = false;
    ringPlayChunk();
    if (gotLast && ringAvail() == 0) {
      hush(32);                                 // 팝 방지 무음
      playing = false; gotLast = false; idleLed(); face(F_IDLE);
      earHoldUntil = millis() + EAR_HOLD_MS;    // 스피커의 꼬리가 가라앉은 뒤에 귀를 연다
      WiFi.setSleep(true);                      // 오디오 세션 끝 → 절전 복귀
      logf("재생 완료 · 언더런 %u회\n", underruns);
    }
  }

  // "답할 것 없음": 헤더만 있는 마지막 청크를 받았다 (재생할 게 없는데 클립이 끝남)
  if (!playing && gotLast && ringAvail() == 0) {
    gotLast = false; awaitingSince = 0;
    if (!lastClipEar) softChirp(320.f, 150);    // 대화 모드에서 흘려보낸 소리(소음, 못 알아들은 말)는 조용히 넘어간다
    idleLed(); face(F_IDLE); if (hasFace && !lastClipEar) { huhAt = millis() | 1; eyes.setFramerate(24); eyes.blink(); }   // 못 알아들었다: 두 번 깜빡
    earHoldUntil = millis() + 200;
    WiFi.setSleep(true);
    logf("답할 것 없음 신호 → 대기\n");
  }

  if (awaitingSince && millis() - awaitingSince > 90000) awaitingSince = 0;   // 답이 영영 안 왔다

  // 대화 모드: 한가하면 귀를 열고, 무슨 일이 생기면(재생할 소리가 왔다) 닫고, 말소리를 들었으면 보낸다
  bool busy = busyNow();
  if (capAlive && (earWait || earHeard) && (busy || !talkOn)) earClose();   // 들은 직후에 재생할 소리가 먼저 와 있었으면 그 말은 버린다
  if (talkOn && !busy && !capAlive && (int32_t)(millis() - earHoldUntil) >= 0) {
    if (!capStart(true)) earHoldUntil = millis() + 5000;         // 힙이 모자라면 5초 뒤에 다시
  }
  if (earHeard) { earHeard = false; recordAndPublish(true); }

  if (digitalRead(BTN) == LOW) {
    if (playing || ringAvail() > 0) {                            // 말하는 중에 눌렀다: 그 말을 끊기만 한다 (남은 청크는 버린다). 대기는 건드리지 않는다
      if (!gotLast && rxClip >= 0) droppingClip = rxClip;
      rw = rr = 0; playing = false; gotLast = false; inUnderrun = false; awaitingSince = 0;
      hush(32); logf("탭 → 재생 끊음\n");
      while (digitalRead(BTN) == LOW) { faceTick(); delay(10); }
      delay(120); btnEdge = false;
      idleLed(); face(F_IDLE); earHoldUntil = millis() + EAR_HOLD_MS; WiFi.setSleep(true);
    } else {
      uint32_t t0 = millis();                                    // 짧게 = 대기와 깨어 있기를 오간다, 1초 길게 = 깨우지 않고 한마디만 녹음
      while (digitalRead(BTN) == LOW && millis() - t0 < 1000) { faceTick(); delay(10); }
      earClose();
      if (digitalRead(BTN) == LOW) {
        led(0,40,0);                                             // 초록이 켜지면 손을 떼고 말한다
        recordAndPublish(false);                                 // 손을 뗄 때부터 녹음한다
      } else {
        talkSet(!talkOn, "버튼");
        delay(120); btnEdge = false;
      }
    }
  }
  if (!playing) delay(10);                      // 재생 중엔 지연 없이 돌기
}
