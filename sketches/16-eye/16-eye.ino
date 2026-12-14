// 눈 — 다이진의 몸에 다는 카메라 (Seeed XIAO ESP32S3 Sense). 아스타가 무엇을 볼 때 한 장을 찍어 우체국으로 보낸다.
//
// 본체(14-daijin)와 따로 도는 보드다. 본체의 핀, 플래시, 힙을 건드리지 않으려고 나눴다 (2026-12-14):
// 키트 카메라를 본체에 꽂으면 화면(8, 9)과 스피커(12, 13)의 핀이 겹치고, 92% 찬 플래시에 카메라 드라이버가 들어가지 않는다.
//
// 토픽 (계정은 eye, voice/mosquitto/daijin.acl):
//   daijin/eye/cmd     ← look            한 장 찍어 frame 으로 보낸다
//                        ota:<url>:<sha> 무선 갱신 (ota.h, 집 노드와 같다)
//   daijin/eye/frame   → JPEG 한 장 통째로. 우체국의 패킷 한도가 64KB 라 FRAME_MAX 를 넘으면 더 눌러서 다시 찍는다
//   daijin/eye/state   → look:ok:<바이트> | look:err:<이유> | ota:...
//   daijin/eye/status  → 30초마다 retained (online, fw, 센서 종류 ...). 끊기면 우체국이 offline 을 남긴다 (LWT)
//
// 찍는 것은 시킬 때뿐이다. 스스로 찍지 않고, 찍은 것을 보드에 남기지 않는다. 언제 볼지는 브레인이 정한다 (voice/daijin_mqtt.py 의 눈).
// 센서는 OV2640 / OV3660 / OV5640 어느 것이 와도 된다 (Seeed 가 바꾸는 중이다).
//
// 빌드: arduino-cli compile --fqbn esp32:esp32:XIAO_ESP32S3:PSRAM=opi sketches/16-eye   (프레임 버퍼는 PSRAM 에 잡는다)
// 필요: secrets.h (sketches/secrets.h.example 를 복사. MQTT_USER 는 eye), ca_cert.h, tls_time.h, broker_choice.h, ota.h (15-home-node 와 같은 사본)
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include "esp_camera.h"
#include "secrets.h"
#include "ca_cert.h"
#include "tls_time.h"
#include "broker_choice.h"
#include "ota.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

// XIAO ESP32S3 Sense 의 카메라 핀 (esp32 코어의 camera_pins.h, CAMERA_MODEL_XIAO_ESP32S3)
#define CAM_XCLK 10
#define CAM_SIOD 40
#define CAM_SIOC 39
#define CAM_Y9 48
#define CAM_Y8 11
#define CAM_Y7 12
#define CAM_Y6 14
#define CAM_Y5 16
#define CAM_Y4 18
#define CAM_Y3 17
#define CAM_Y2 15
#define CAM_VSYNC 38
#define CAM_HREF 47
#define CAM_PCLK 13
#define LED_PIN 21                                   // 보드의 주황 LED (LOW 가 켜짐). 몸 안이라 밖에서는 안 보인다: 디버깅용

const char* T_CMD    = "daijin/eye/cmd";
const char* T_FRAME  = "daijin/eye/frame";
const char* T_STATE  = "daijin/eye/state";
const char* T_STATUS = "daijin/eye/status";
const size_t FRAME_MAX = 60000;                      // 우체국의 max_packet_size 65536 아래로 (토픽과 머리 몫을 남긴다)

WiFiMulti        multi;
WiFiClientSecure net;
PubSubClient     mqtt(net);
BrokerChoice     broker;
String clientId, pendingCmd;
uint32_t lastBeat = 0;
bool camOk = false;
uint16_t camPid = 0;
int camQuality = 12;                                 // JPEG 품질 (숫자가 클수록 더 누른다). 한도를 넘으면 스스로 올린다

void ack(const String& what) { mqtt.publish(T_STATE, what.c_str(), false); }

bool camBegin() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0; c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = CAM_Y2; c.pin_d1 = CAM_Y3; c.pin_d2 = CAM_Y4; c.pin_d3 = CAM_Y5; c.pin_d4 = CAM_Y6; c.pin_d5 = CAM_Y7; c.pin_d6 = CAM_Y8; c.pin_d7 = CAM_Y9;
  c.pin_xclk = CAM_XCLK; c.pin_pclk = CAM_PCLK; c.pin_vsync = CAM_VSYNC; c.pin_href = CAM_HREF;
  c.pin_sccb_sda = CAM_SIOD; c.pin_sccb_scl = CAM_SIOC; c.pin_pwdn = -1; c.pin_reset = -1;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_VGA;                      // 640 x 480: 사람과 방을 알아보기에 넉넉하고 한 장이 20~45KB
  c.jpeg_quality = camQuality;
  c.fb_count = 1; c.fb_location = CAMERA_FB_IN_PSRAM; c.grab_mode = CAMERA_GRAB_LATEST;
  if (esp_camera_init(&c) != ESP_OK) return false;
  sensor_t* s = esp_camera_sensor_get();
  camPid = s ? s->id.PID : 0;
  if (s && camPid == OV3660_PID) { s->set_vflip(s, 1); s->set_brightness(s, 1); s->set_saturation(s, -2); }   // 이 센서는 처음에 뒤집혀 있고 색이 진하다 (코어의 예제와 같다)
  return true;
}

// 한 장 찍어 보낸다. 버퍼에 남아 있던 옛 장면은 버리고 지금 것을 잡는다.
void look() {
  if (!camOk) { ack("look:err:no-camera"); return; }
  digitalWrite(LED_PIN, LOW);
  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) { esp_camera_fb_return(fb); fb = esp_camera_fb_get(); }
  for (int i = 0; fb && fb->len > FRAME_MAX && i < 3; i++) {   // 너무 크다 (잔무늬가 많은 장면): 더 눌러서 다시
    esp_camera_fb_return(fb);
    camQuality = min(camQuality + 6, 40);
    sensor_t* s = esp_camera_sensor_get(); if (s) s->set_quality(s, camQuality);
    delay(120);
    fb = esp_camera_fb_get(); if (fb) { esp_camera_fb_return(fb); fb = esp_camera_fb_get(); }
  }
  if (!fb) { digitalWrite(LED_PIN, HIGH); ack("look:err:capture"); return; }
  if (fb->len > FRAME_MAX) { size_t n = fb->len; esp_camera_fb_return(fb); digitalWrite(LED_PIN, HIGH); ack("look:err:too-big:" + String(n)); return; }
  bool ok = mqtt.beginPublish(T_FRAME, fb->len, false);          // 통째로 한 메시지: 버퍼에 담지 않고 흘려 쓴다
  for (size_t off = 0; ok && off < fb->len; off += 1024) ok = mqtt.write(fb->buf + off, min((size_t)1024, fb->len - off)) > 0;
  ok = mqtt.endPublish() && ok;
  size_t n = fb->len;
  esp_camera_fb_return(fb);
  digitalWrite(LED_PIN, HIGH);
  ack(ok ? "look:ok:" + String(n) : String("look:err:publish"));
}

void runCmd(const String& cmd) {
  if (cmd == "look") { look(); return; }
  if (cmd.startsWith("ota:")) {
    String why;
    if (!otaAccepts(cmd, !broker.onLocal, &why)) { ack(why); return; }
    ack("ota:start");
    mqtt.loop(); delay(100); mqtt.disconnect(); net.stop();
    esp_camera_deinit(); camOk = false;                            // 받는 동안 PSRAM 과 버스를 비운다 (성공하면 재부팅, 실패하면 아래에서 다시 연다)
    otaCommand(cmd, ISRG_ROOT_X1, !broker.onLocal);
    Serial.println(otaResult);
    camOk = camBegin();
    return;
  }
  ack("err:unknown:" + cmd);
}

void onMessage(char* t, byte* p, unsigned int n) {                 // 콜백은 받아 두기만 한다: 찍고 보내는 일은 loop() 가 한다
  if (strcmp(t, T_CMD) != 0) return;
  pendingCmd = ""; for (unsigned i = 0; i < n; i++) pendingCmd += (char)p[i];
}

void heartbeat() {
  if (millis() - lastBeat < 30000 && lastBeat != 0) return;
  lastBeat = millis();
  char js[300];
  snprintf(js, sizeof(js),
    "{\"online\":true,\"node\":\"eye\",\"ts\":%ld,\"up_s\":%lu,\"rssi\":%d,\"chip_c\":%.1f,\"heap\":%u,\"psram\":%u,\"cam\":\"%s\",\"broker\":\"%s\",\"fw\":\"%s\"}",
    (long)time(nullptr), millis() / 1000UL, WiFi.RSSI(), temperatureRead(), ESP.getFreeHeap(), ESP.getFreePsram(),
    !camOk ? "none" : camPid == OV2640_PID ? "ov2640" : camPid == OV3660_PID ? "ov3660" : camPid == OV5640_PID ? "ov5640" : "other",
    broker.name(), FW_VERSION);
  mqtt.publish(T_STATUS, (const uint8_t*)js, strlen(js), true);
}

bool connectWiFi(uint32_t budgetMs) {
  WiFi.mode(WIFI_STA);
  uint32_t t0 = millis();
  while (millis() - t0 < budgetMs) { if (multi.run(7000) == WL_CONNECTED) return true; delay(300); }
  return false;
}

void setup() {
  Serial.begin(115200); delay(200);
  pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, HIGH);
  clientId = String("eye-") + String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFF), HEX);
  camOk = camBegin();
  Serial.printf("카메라 %s (PID 0x%04x), PSRAM %u\n", camOk ? "OK" : "없음", camPid, ESP.getFreePsram());
#ifdef WIFI_SSID
  multi.addAP(WIFI_SSID, WIFI_PASS);
#endif
#ifdef WIFI_SSID2
  multi.addAP(WIFI_SSID2, WIFI_PASS2);
#endif
#ifdef WIFI_SSID3
  multi.addAP(WIFI_SSID3, WIFI_PASS3);
#endif
  if (!connectWiFi(40000)) ESP.restart();
  WiFi.setSleep(true);                                             // 몸 안에서 늘 켜져 있다: 쉬는 동안의 전류와 열을 줄인다 (look 이 0.1초쯤 늦게 닿는다)
  Serial.printf("WiFi OK: %s (%s)\n", WiFi.localIP().toString().c_str(), WiFi.SSID().c_str());
  if (syncClock()) { broker.begin(net, mqtt, true); Serial.printf("time OK (%s) → CA 검증\n", clockSource); }
  else if (broker.enabled()) { broker.begin(net, mqtt, false); Serial.println("시각 동기 실패 → 집 우체국으로 시작"); }
  else { Serial.println("시각 동기 실패 → 검증을 끄지 않고 10초 뒤 재부팅"); delay(10000); ESP.restart(); }
  mqtt.setCallback(onMessage);
  mqtt.setBufferSize(512);                                         // 받는 것은 명령뿐 (ota:<url>:<sha> 가 가장 길다). 보내는 사진은 버퍼를 거치지 않는다
  mqtt.setKeepAlive(15);
  mqtt.setSocketTimeout(30);
}

void loop() {
  otaWatch();
  if (WiFi.status() != WL_CONNECTED) { Serial.println("WiFi 끊김 → 재접속"); if (!connectWiFi(20000)) ESP.restart(); }
  if (!mqtt.connected()) {
    if (broker.choose()) Serial.printf("우체국 바꿈 → %s\n", broker.name());
    bool ok = mqtt.connect(clientId.c_str(), broker.user(), broker.pass(), T_STATUS, 1, true, "{\"online\":false,\"node\":\"eye\"}");
    ok = broker.result(ok);
    if (ok) {
      mqtt.subscribe(T_CMD);
      lastBeat = 0; heartbeat();
      otaConfirm(!broker.onLocal);
      if (otaResult.length()) { ack(otaResult); otaResult = ""; }
    } else { Serial.printf("MQTT 실패(rc=%d)\n", mqtt.state()); delay(3000); return; }
  }
  mqtt.loop();
  if (pendingCmd.length()) { String c = pendingCmd; pendingCmd = ""; runCmd(c); }
  heartbeat();
  if (broker.dueForCloud()) mqtt.disconnect();
  delay(5);
}
