/* ============================================================================
   Kozalabb RoboHockey - DualSense (PS5) Doğrudan Bluetooth + ADAPTIVE TRIGGER
   ----------------------------------------------------------------------------
   - WiFi/AP/UDP yok. Kumanda ESP32'ye doğrudan, KABLOSUZ (Bluepad32 / dahili BT).
   - Sürüş (YARIŞ/ARCADE): R2 = ileri gaz, L2 = geri/fren, sol çubuk X = direksiyon.
   - ○ (yuvarlak)  = TURBO BOOST (hız limitini aşar, tam güç).
   - D-pad ↑ / ↓   = varsayılan hız limiti ayarı (ışık o an seviyeyi gösterir).
   - GERÇEK ADAPTIVE TRIGGER + haptik "motor sesi" simülasyonu.
   - Araç LED şeridi + DualSense lightbar senkron.

   *** THREAD-SAFETY (ÇOK ÖNEMLİ) ***
   Bluepad32 ve BTstack çok-görevli (thread-safe) DEĞİLDİR. Tüm BT çıkış
   fonksiyonları (lightbar/rumble/player LED/adaptive trigger) YALNIZCA BTstack
   görevinden çağrılmalıdır. Arduino loop'u AYRI bir görevde çalışır; oradan
   doğrudan BT fonksiyonu çağırmak hci tampon bozulmasına / "Interrupt wdt
   timeout" / "hci_reserve_packet_buffer" reset'ine yol açar.
   ÇÖZÜM: loop sadece HEDEF çıkış değerlerini hesaplar; gerçek gönderim
   btstack_run_loop_execute_on_main_thread() ile BTstack görevine zamanlanan
   outApplyCb() içinde, her seferinde TEK rapor olarak yapılır.
   (Girişleri loop'tan okumak güvenli: BP32.update() veriyi önbelleğe alır.)

   KURULUM: "esp32_bluepad32" kart paketi + Adafruit_NeoPixel.
   NOT: DualSense HOPARLÖRÜ Bluepad32'de desteklenmiyor; "motor sesi" haptikle verilir.
   ADAPTIVE TRIGGER'ı kapatmak istersen ENABLE_ADAPTIVE_TRIGGERS = 0 yap.
   DONANIM UYARISI: GPIO12 (LEFT_MOTOR_EN) strapping pin.
   ============================================================================ */

#include <Bluepad32.h>
#include <Adafruit_NeoPixel.h>
#include <string.h>

// Çekirdek BT fonksiyonları (lightbar/rumble/player/trigger) + run loop zamanlama
extern "C" {
  #include <btstack_run_loop.h>
  #include <uni_hid_device.h>
  #include <parser/uni_hid_parser_ds5.h>
}

#define ENABLE_ADAPTIVE_TRIGGERS  1
#define ENABLE_MIC_LED            1   // mute tuşu mic LED'i (ham rapor); derlenmezse 0 yap

// ----------------------------------------------------------------------------
//  MOTOR PINLERI
// ----------------------------------------------------------------------------
#define LEFT_MOTOR_FWD   14   // AIN1
#define LEFT_MOTOR_BWD   12   // AIN2  (DİKKAT: strapping pin)
#define LEFT_MOTOR_EN    13   // PWM-A
#define RIGHT_MOTOR_FWD  27   // BIN1
#define RIGHT_MOTOR_BWD  26   // BIN2
#define RIGHT_MOTOR_EN   25   // PWM-B
#define LEFT_PWM_CH      0
#define RIGHT_PWM_CH     1

const bool INVERT_LEFT  = false;
const bool INVERT_RIGHT = false;

// ----------------------------------------------------------------------------
//  LED ŞERİT
// ----------------------------------------------------------------------------
#define LED_PIN     4
#define NUMPIXELS   3
Adafruit_NeoPixel pixels(NUMPIXELS, LED_PIN, NEO_GRB + NEO_KHZ800);

// Buzzer (pasif/aktif) - LEDC kanal 2 (0,1 motorlarda)
#define BUZZER_PIN  32
#define BUZZER_CH   2

#define DPAD_UP    0x01
#define DPAD_DOWN  0x02
#define DPAD_RIGHT 0x04
#define DPAD_LEFT  0x08

// ----------------------------------------------------------------------------
//  SÜRÜŞ AYARLARI
// ----------------------------------------------------------------------------
const int pwmFreq        = 5000;
const int pwmResolution  = 8;
const int MAX_SPEED      = 255;
const int STICK_DEADZONE = 60;
const int TRIG_DEADZONE  = 20;
const int MOTOR_DEADZONE = 25;

// Ayarlanabilir hız limiti (D-pad ↑/↓)
int speedLimit          = 170;
const int LIMIT_MIN     = 90;
const int LIMIT_MAX     = 255;
const int LIMIT_STEP    = 16;

// Ayarlanabilir dönüş (direksiyon) hızı (D-pad ←/→)
int steerLimit          = 200;
const int STEER_MIN     = 70;
const int STEER_LIM_MAX = 255;
const int STEER_STEP    = 16;

// ----------------------------------------------------------------------------
//  DURUM
// ----------------------------------------------------------------------------
enum DriveState {
  ST_DISCONNECTED, ST_IDLE, ST_FORWARD, ST_REVERSE, ST_TURNING, ST_BOOST, ST_STALL
};
DriveState currentState = ST_DISCONNECTED;

ControllerPtr myController = nullptr;

// ----------------------------------------------------------------------------
//  HEDEF ÇIKIŞLAR (loop yazar) / SON GÖNDERİLEN (callback günceller)
// ----------------------------------------------------------------------------
volatile uint8_t dLbR = 0, dLbG = 0, dLbB = 0;
uint8_t sLbR = 255, sLbG = 255, sLbB = 255;
volatile uint8_t dWeak = 0, dStrong = 0;
uint8_t sWeak = 255, sStrong = 255;
unsigned long lastRumbleSend = 0;
const unsigned long RUMBLE_REFRESH_MS = 200;
volatile uint8_t dPlayerMask = 0x01;
uint8_t sPlayerMask = 0xFF;

unsigned long lastBtSend = 0;
const unsigned long BT_GAP_MS = 55;

// BTstack görevine zamanlama
btstack_context_callback_registration_t outCbReg;
volatile bool outQueued = false;

// Ayar (hız/dönüş) ışık overlay'i + boost efekti
unsigned long lastAdjust  = 0;
int           adjustMode  = 0;           // 1=hız, 2=dönüş
unsigned long lastDpadStep = 0;
bool          prevBoost   = false;
int           boostFxType  = 0;          // 0=yok 1=açılış 2=kapanış
unsigned long boostFxStart = 0;
const unsigned long BOOST_FX_MS = 350;

unsigned long lastVis = 0;
const unsigned long VIS_REFRESH_MS = 25;

// ---- BUZZER (X tuşu çalar, L1 mod değiştirir) ----
struct BzNote { uint16_t f; uint16_t d; };           // f=0 -> sessizlik
const BzNote BZ_HORN[]   = {{400,180},{0,60},{400,300}};                 // korna
const BzNote BZ_SIREN[]  = {{900,220},{600,220},{900,220},{600,220},{900,220},{600,220}}; // siren
const BzNote BZ_MELODY[] = {{523,140},{659,140},{784,140},{1047,280}};   // melodi
const BzNote BZ_BEEP[]   = {{1500,90},{0,130},{1500,90},{0,130},{1500,90}}; // bip-bip
const BzNote* const BZ_SEQ[] = {BZ_HORN, BZ_SIREN, BZ_MELODY, BZ_BEEP};
const int     BZ_LEN[]       = {3, 6, 4, 5};
const char*   BZ_NAME[]      = {"Korna", "Siren", "Melodi", "Bip"};
const int     BZ_MODES       = 4;
// Player LED'leri: bu DualSense'te yanan ışık sayısı = (değer mod 5).
// Yani 1,2,3,4 doğrudan 1,2,3,4 ışık yakar (en az 1, hiç 0 yok).
uint8_t       BZ_LED[]       = {1, 2, 3, 4};

int buzzerMode = 0;
const BzNote* bzSeq = nullptr;
int           bzLen = 0, bzIdx = 0;
bool          bzPlaying = false;
bool          bzHold = false;            // X basılı tutuldukça döngü
unsigned long bzNoteStart = 0;
bool prevCross = false, prevL1 = false, prevR1 = false;

// ---- SESSİZ MOD (mute tuşu): tüm tetik + titreşim kapanır, mic LED yanar ----
volatile bool silentMode = false;
bool prevMute = false;
#if ENABLE_MIC_LED
volatile bool micLedDirty = false;
#endif

#if ENABLE_ADAPTIVE_TRIGGERS
ds5_adaptive_trigger_effect_t dTrigL, dTrigR;
ds5_adaptive_trigger_effect_t sTrigL, sTrigR;
volatile bool trigLDirty = false, trigRDirty = false;
bool trigInit = false;
#endif

// ============================================================================
//  BAĞLANTI CALLBACK'LERI  (BTstack görevinde çalışır)
// ============================================================================
void onConnectedController(ControllerPtr ctl) {
  if (myController == nullptr) {
    myController = ctl;
    Serial.println("DualSense baglandi!");
    sLbR = sLbG = sLbB = 255;            // tüm çıkışları yeniden gönder
    sWeak = sStrong = 255;
    sPlayerMask = 0xFF; dPlayerMask = 0x01;
#if ENABLE_ADAPTIVE_TRIGGERS
    trigInit = false; trigLDirty = trigRDirty = false;
#endif
  } else {
    Serial.println("Ekstra kumanda reddedildi.");
  }
}

void onDisconnectedController(ControllerPtr ctl) {
  if (myController == ctl) {
    myController = nullptr;
    Serial.println("DualSense baglantisi koptu.");
#if ENABLE_ADAPTIVE_TRIGGERS
    trigInit = false; trigLDirty = trigRDirty = false;
#endif
  }
}

// ============================================================================
//  SETUP
// ============================================================================
void setup() {
  Serial.begin(115200);

  pinMode(LEFT_MOTOR_FWD, OUTPUT);  pinMode(LEFT_MOTOR_BWD, OUTPUT);
  pinMode(RIGHT_MOTOR_FWD, OUTPUT); pinMode(RIGHT_MOTOR_BWD, OUTPUT);
  ledcSetup(LEFT_PWM_CH,  pwmFreq, pwmResolution);
  ledcSetup(RIGHT_PWM_CH, pwmFreq, pwmResolution);
  ledcAttachPin(LEFT_MOTOR_EN,  LEFT_PWM_CH);
  ledcAttachPin(RIGHT_MOTOR_EN, RIGHT_PWM_CH);
  stopMotors();

  ledcSetup(BUZZER_CH, 2000, 8);          // buzzer ton kanalı
  ledcAttachPin(BUZZER_PIN, BUZZER_CH);
  ledcWriteTone(BUZZER_CH, 0);            // sessiz başla

  pixels.begin();
  pixels.setBrightness(80);
  pixels.clear();
  pixels.show();

  Serial.printf("Bluepad32 firmware: %s\n", BP32.firmwareVersion());
  BP32.setup(&onConnectedController, &onDisconnectedController);
  BP32.enableVirtualDevice(false);

  Serial.println("Kozalabb RoboHockey - DualSense modu hazir. Kumandayi eslestir.");
}

// ============================================================================
//  LOOP  (Arduino görevi - SADECE hesaplar, doğrudan BT göndermez)
// ============================================================================
void loop() {
  BP32.update();

  if (myController && myController->isConnected()) {
    handleController(myController);
  } else {
    stopMotors();
    currentState = ST_DISCONNECTED;
  }

  unsigned long now = millis();
  computeVisuals(now);     // hedef çıkışları hesaplar
  requestOutput(now);      // gönderimi BTstack görevine zamanlar (rate-limited)
  updateBuzzer(now);       // buzzer ton dizisi (bloklamaz)

  delay(5);
}

// ============================================================================
//  KUMANDA İŞLEME
// ============================================================================
void handleController(ControllerPtr ctl) {
  unsigned long now = millis();

  uint8_t dp = ctl->dpad();
  if (dp && (now - lastDpadStep > 160)) {
    if (dp & DPAD_UP)    speedLimit = min(LIMIT_MAX, speedLimit + LIMIT_STEP);
    if (dp & DPAD_DOWN)  speedLimit = max(LIMIT_MIN, speedLimit - LIMIT_STEP);
    if (dp & DPAD_RIGHT) steerLimit = min(STEER_LIM_MAX, steerLimit + STEER_STEP);
    if (dp & DPAD_LEFT)  steerLimit = max(STEER_MIN,     steerLimit - STEER_STEP);
    if (dp & (DPAD_UP | DPAD_DOWN))    { adjustMode = 1; lastAdjust = now; }  // hız
    if (dp & (DPAD_LEFT | DPAD_RIGHT)) { adjustMode = 2; lastAdjust = now; }  // dönüş
    lastDpadStep = now;
  }

  int fwd = ctl->throttle();
  int rev = ctl->brake();
  if (fwd < TRIG_DEADZONE) fwd = 0;
  if (rev < TRIG_DEADZONE) rev = 0;

  // --- Buzzer: X (cross) basılı tutuldukça çalar; R1/L1 mod değiştirir ---
  bool cross = ctl->a();               // ✕ = buzzer çal (basılı tut)
  if (cross && !prevCross) startBuzzer(buzzerMode, true);   // basışta başlat + döngü
  if (!cross && prevCross) stopBuzzer();                     // bırakışta sustur
  prevCross = cross;
  bool r1 = ctl->r1();                 // R1 = sonraki mod (+ önizleme, tek sefer)
  if (r1 && !prevR1) {
    buzzerMode = (buzzerMode + 1) % BZ_MODES;
    Serial.printf("Buzzer mod: %s\n", BZ_NAME[buzzerMode]);
    startBuzzer(buzzerMode, false);
  }
  prevR1 = r1;
  bool l1 = ctl->l1();                 // L1 = önceki mod (+ önizleme, tek sefer)
  if (l1 && !prevL1) {
    buzzerMode = (buzzerMode + BZ_MODES - 1) % BZ_MODES;
    Serial.printf("Buzzer mod: %s\n", BZ_NAME[buzzerMode]);
    startBuzzer(buzzerMode, false);
  }
  prevL1 = l1;

  // --- Mute tuşu: sessiz mod aç/kapa (tetik + titreşim kapanır, mic LED yanar) ---
  bool mute = ctl->miscCapture();      // DualSense mute/mikrofon tuşu
  if (mute && !prevMute) {
    silentMode = !silentMode;
    Serial.printf("Sessiz mod: %s\n", silentMode ? "ACIK" : "kapali");
#if ENABLE_MIC_LED
    micLedDirty = true;
#endif
  }
  prevMute = mute;

  bool boost = ctl->b();               // ○ = turbo
  int  cap   = boost ? MAX_SPEED : speedLimit;

  if (boost && !prevBoost)      { boostFxType = 1; boostFxStart = now; }
  else if (!boost && prevBoost) { boostFxType = 2; boostFxStart = now; }
  prevBoost = boost;

  long net   = (long)fwd - (long)rev;
  int  speed = map(net, -1023, 1023, -cap, cap);

  int sx = ctl->axisX();
  if (abs(sx) < STICK_DEADZONE) sx = 0;
  int steer = map(sx, -512, 511, -steerLimit, steerLimit);

  int left  = constrain(speed + steer, -MAX_SPEED, MAX_SPEED);
  int right = constrain(speed - steer, -MAX_SPEED, MAX_SPEED);

  bool stall  = (fwd > 200 && rev > 200);
  bool moving = (abs(left) > MOTOR_DEADZONE || abs(right) > MOTOR_DEADZONE);

  if (stall)                                currentState = ST_STALL;
  else if (!moving)                         currentState = ST_IDLE;
  else if (boost && speed > MOTOR_DEADZONE) currentState = ST_BOOST;
  else if (speed > MOTOR_DEADZONE)          currentState = ST_FORWARD;
  else if (speed < -MOTOR_DEADZONE)         currentState = ST_REVERSE;
  else                                      currentState = ST_TURNING;

  robotSur(left, right);

#if ENABLE_ADAPTIVE_TRIGGERS
  updateDesiredTriggers(currentState, fwd, rev);
#endif
}

// ============================================================================
//  MOTOR SÜRÜŞ
// ============================================================================
void robotSur(int left, int right) {
  if (INVERT_LEFT)  left  = -left;
  if (INVERT_RIGHT) right = -right;
  driveMotor(LEFT_MOTOR_FWD,  LEFT_MOTOR_BWD,  LEFT_PWM_CH,  left);
  driveMotor(RIGHT_MOTOR_FWD, RIGHT_MOTOR_BWD, RIGHT_PWM_CH, right);
}

void driveMotor(int fwdPin, int bwdPin, int pwmCh, int val) {
  if (abs(val) <= MOTOR_DEADZONE) {
    digitalWrite(fwdPin, LOW); digitalWrite(bwdPin, LOW); ledcWrite(pwmCh, 0);
  } else if (val > 0) {
    digitalWrite(fwdPin, HIGH); digitalWrite(bwdPin, LOW); ledcWrite(pwmCh, abs(val));
  } else {
    digitalWrite(fwdPin, LOW); digitalWrite(bwdPin, HIGH); ledcWrite(pwmCh, abs(val));
  }
}

void stopMotors() {
  digitalWrite(LEFT_MOTOR_FWD, LOW);  digitalWrite(LEFT_MOTOR_BWD, LOW);
  digitalWrite(RIGHT_MOTOR_FWD, LOW); digitalWrite(RIGHT_MOTOR_BWD, LOW);
  ledcWrite(LEFT_PWM_CH, 0); ledcWrite(RIGHT_PWM_CH, 0);
}

// ============================================================================
//  GÖRSEL + HEDEF ÇIKIŞ HESABI (BT göndermez)
// ============================================================================
void computeVisuals(unsigned long now) {
  if (now - lastVis < VIS_REFRESH_MS) return;
  lastVis = now;

  uint8_t breath = triWave(now, 2200);
  uint8_t pulse  = triWave(now, 500);

  int mag = 0;
  if (myController && myController->isConnected()) {
    int spd = constrain(map((long)myController->throttle() - myController->brake(),
                            -1023, 1023, -MAX_SPEED, MAX_SPEED), -255, 255);
    int str = map(myController->axisX(), -512, 511, -steerLimit, steerLimit);
    mag = max(abs(spd), abs(str));
  }

  uint8_t r = 0, g = 0, b = 0;

  if (now - lastAdjust < 1200) {
    uint8_t p = (pulse > 128) ? 255 : 120;
    if (adjustMode == 2) {                 // DÖNÜŞ ayarı: mavi(yavaş) -> magenta(hızlı)
      int lvl = map(steerLimit, STEER_MIN, STEER_LIM_MAX, 0, 255);
      r = (uint8_t)((lvl * p) / 255);
      g = 10;
      b = p;
    } else {                               // HIZ ayarı: yeşil(yavaş) -> kırmızı(hızlı)
      int lvl = map(speedLimit, LIMIT_MIN, LIMIT_MAX, 0, 255);
      r = (uint8_t)((lvl * p) / 255);
      g = (uint8_t)(((255 - lvl) * p) / 255);
      b = 30;
    }
  } else {
    switch (currentState) {
      case ST_DISCONNECTED: { uint8_t v = 40 + breath / 3; r = v; break; }
      case ST_IDLE:         { uint8_t v = 30 + breath / 2; b = v; break; }
      case ST_FORWARD:      g = map(mag, 0, 255, 80, 255); break;
      case ST_REVERSE: { uint8_t v = (pulse > 128) ? 255 : 40; r = v; g = (v == 255) ? 90 : 15; break; }
      case ST_TURNING:      g = map(mag, 0, steerLimit, 60, 200); b = map(mag, 0, steerLimit, 120, 255); break;
      case ST_BOOST:        { uint8_t v = (pulse > 128) ? 255 : 120; r = v; g = (uint8_t)(v / 3); b = v; break; }
      case ST_STALL:        r = 255; g = 40; break;
    }
  }

  setLedColor(r, g, b);
  dLbR = (r / 64) * 64; dLbG = (g / 64) * 64; dLbB = (b / 64) * 64;

  uint8_t weak = 0, strong = 0;
  computeEngineHaptics(now, mag, weak, strong);
  dWeak = (weak / 16) * 16; dStrong = (strong / 16) * 16;

  // Player LED'leri = buzzer modu (Sony oyuncu desenleri -> 1,2,3,4 ışık)
  dPlayerMask = BZ_LED[buzzerMode];
}

// ============================================================================
//  HAPTİK "MOTOR SESİ" SİMÜLASYONU
// ============================================================================
void computeEngineHaptics(unsigned long now, int mag, uint8_t& weak, uint8_t& strong) {
  weak = 0; strong = 0;
  if (silentMode) return;              // sessiz mod: hiç titreşim yok

  if (boostFxType != 0) {
    unsigned long e = now - boostFxStart;
    if (e < BOOST_FX_MS) {
      if (boostFxType == 1) { strong = map(e, 0, BOOST_FX_MS, 70, 255); weak = map(e, 0, BOOST_FX_MS, 40, 180); }
      else                  { strong = map(e, 0, BOOST_FX_MS, 220, 0);  weak = map(e, 0, BOOST_FX_MS, 150, 0); }
      return;
    }
    boostFxType = 0;
  }

  switch (currentState) {
    case ST_IDLE:    weak = 0; strong = 0; break;        // boşta kapalı
    case ST_FORWARD:
    case ST_REVERSE:                                     // geri de ileri gibi: SABİT, hıza orantılı
      weak   = map(mag, 0, 255, 45, 150);
      strong = map(mag, 0, 255, 10, 75);
      break;
    // boost = tam gaz forward'ın AYNI karakteri (weak ağırlıklı) ama daha güçlü
    case ST_BOOST:   weak = 255; strong = 140; break;
    case ST_TURNING: weak = map(mag, 0, steerLimit, 30, 90); break;
    case ST_STALL:   weak = 70; strong = 230; break;
    default:         weak = 0; strong = 0; break;
  }
}

// ============================================================================
//  BTstack GÖREVİNDE çalışan ÇIKIŞ GÖNDERİCİ (her çağrıda TEK rapor)
//  Öncelik: tetikL > tetikR > lightbar > player LED > rumble
// ============================================================================
static uni_hid_device_t* findDualSense() {
  for (int i = 0; i < 4; i++) {
    uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(i);
    if (d && d->vendor_id == 0x054c &&
        (d->product_id == 0x0ce6 || d->product_id == 0x0df2)) return d;
  }
  return nullptr;
}

#if ENABLE_MIC_LED
// DS5 output raporu (Bluepad32 çekirdeğindeki ds5_output_report_t ile birebir).
// Bluepad32 mic LED için public API sunmadığından raporu elle kuruyoruz.
typedef struct __attribute__((packed)) {
  uint8_t transaction_type, report_id, seq_tag, tag, valid_flag0, valid_flag1, motor_right, motor_left;
  uint8_t reserved1[4];
  uint8_t mute_button_led, power_save_control;
  uint8_t right_trigger_ffb[11], left_trigger_ffb[11];
  uint8_t reserved2[6];
  uint8_t valid_flag2;
  uint8_t reserved3[2];
  uint8_t lightbar_setup, led_brightness, player_leds, lightbar_red, lightbar_green, lightbar_blue;
  uint8_t reserved4[24];
  uint32_t crc32;
} Ds5OutReport;   // sizeof = 79

// uni_hid_device_send_intr_report header'da bildirilmemişse aç:
extern "C" void uni_hid_device_send_intr_report(uni_hid_device_t* d, const uint8_t* r, uint16_t len);

static uint32_t ds5Crc32(const uint8_t* data, size_t len) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    c ^= data[i];
    for (int j = 0; j < 8; j++) c = (c >> 1) ^ (0xEDB88820u & (uint32_t)(-(int32_t)(c & 1)));
  }
  return ~c;
}

static uint8_t micSeq = 0;
void sendMicLedRaw(uni_hid_device_t* d, bool on) {
  Ds5OutReport out;
  memset(&out, 0, sizeof(out));
  out.transaction_type = 0xA2;          // (DATA<<4)|OUTPUT
  out.report_id = 0x31;
  out.tag = 0x10;
  out.seq_tag = (uint8_t)(micSeq << 4);
  if (++micSeq >= 15) micSeq = 0;
  out.valid_flag1 = 0x01;               // MIC_MUTE_LED_CONTROL_ENABLE
  out.mute_button_led = on ? 1 : 0;     // 1=yanık, 0=sönük
  out.crc32 = ds5Crc32((uint8_t*)&out, sizeof(out) - 4);
  uni_hid_device_send_intr_report(d, (uint8_t*)&out, (uint16_t)sizeof(out));
}
#endif  // ENABLE_MIC_LED

void outApplyCb(void* ctx) {
  outQueued = false;
  uni_hid_device_t* d = findDualSense();
  if (!d) return;
  unsigned long now = millis();

#if ENABLE_MIC_LED
  if (micLedDirty) { sendMicLedRaw(d, silentMode); micLedDirty = false; return; }
#endif

#if ENABLE_ADAPTIVE_TRIGGERS
  if (trigLDirty) { ds5_set_adaptive_trigger_effect(d, UNI_ADAPTIVE_TRIGGER_TYPE_LEFT,  &dTrigL); trigLDirty = false; return; }
  if (trigRDirty) { ds5_set_adaptive_trigger_effect(d, UNI_ADAPTIVE_TRIGGER_TYPE_RIGHT, &dTrigR); trigRDirty = false; return; }
#endif

  if (dLbR != sLbR || dLbG != sLbG || dLbB != sLbB) {
    uni_hid_parser_ds5_set_lightbar_color(d, dLbR, dLbG, dLbB);
    sLbR = dLbR; sLbG = dLbG; sLbB = dLbB; return;
  }
  if (dPlayerMask != sPlayerMask) {
    uni_hid_parser_ds5_set_player_leds(d, dPlayerMask);
    sPlayerMask = dPlayerMask; return;
  }
  bool rumbleChanged = (dWeak != sWeak || dStrong != sStrong);
  bool rumbleRefresh = (now - lastRumbleSend >= RUMBLE_REFRESH_MS) && (dWeak > 0 || dStrong > 0);
  if (rumbleChanged || rumbleRefresh) {
    uni_hid_parser_ds5_play_dual_rumble(d, 0, RUMBLE_REFRESH_MS + 100, dWeak, dStrong);
    sWeak = dWeak; sStrong = dStrong; lastRumbleSend = now; return;
  }
}

// Arduino görevinden: gönderim varsa BTstack görevine TEK callback zamanla.
// btstack_run_loop_execute_on_main_thread başka görevden çağrılabilir (thread-safe).
void requestOutput(unsigned long now) {
  if (!myController || !myController->isConnected()) return;
  if (outQueued) return;
  if (now - lastBtSend < BT_GAP_MS) return;

  bool rumbleRefresh = (now - lastRumbleSend >= RUMBLE_REFRESH_MS) && (dWeak > 0 || dStrong > 0);
  bool pending =
#if ENABLE_MIC_LED
      micLedDirty ||
#endif
#if ENABLE_ADAPTIVE_TRIGGERS
      trigLDirty || trigRDirty ||
#endif
      (dLbR != sLbR || dLbG != sLbG || dLbB != sLbB) ||
      (dPlayerMask != sPlayerMask) ||
      (dWeak != sWeak || dStrong != sStrong) || rumbleRefresh;

  if (!pending) return;

  outQueued = true;
  lastBtSend = now;
  outCbReg.callback = &outApplyCb;
  outCbReg.context = NULL;
  btstack_run_loop_execute_on_main_thread(&outCbReg);
}

// ============================================================================
//  ADAPTIVE TRIGGER HEDEFLERİ (yalnızca değişen tetik işaretlenir)
//  Aralıklar (v4.1.0): position 0..9, strength 0..8, amplitude 1..8.
// ============================================================================
#if ENABLE_ADAPTIVE_TRIGGERS
void updateDesiredTriggers(DriveState st, int fwd, int rev) {
  int tb = fwd / 256;
  int bb = rev / 256;

  ds5_adaptive_trigger_effect_t off = ds5_new_adaptive_trigger_effect_off();
  ds5_adaptive_trigger_effect_t L = off, R = off;

  if (!silentMode)                     // sessiz modda her iki tetik de OFF kalır
  switch (st) {
    case ST_IDLE:
    case ST_TURNING:
      R = ds5_new_adaptive_trigger_effect_feedback(0, 2);
      L = ds5_new_adaptive_trigger_effect_feedback(0, 3);
      break;
    case ST_FORWARD:
      R = ds5_new_adaptive_trigger_effect_feedback(0, constrain(5 + tb, 5, 8));
      break;
    case ST_BOOST:
      R = ds5_new_adaptive_trigger_effect_weapon(2, 8, 8);
      break;
    case ST_REVERSE:
      L = ds5_new_adaptive_trigger_effect_feedback(0, constrain(5 + bb, 5, 8));
      break;
    case ST_STALL:
      R = ds5_new_adaptive_trigger_effect_vibration(0, 8, 10);
      L = ds5_new_adaptive_trigger_effect_vibration(0, 8, 10);
      break;
    default: break;
  }

  if (!trigInit || memcmp(&L, &sTrigL, sizeof(L)) != 0) { dTrigL = L; sTrigL = L; trigLDirty = true; }
  if (!trigInit || memcmp(&R, &sTrigR, sizeof(R)) != 0) { dTrigR = R; sTrigR = R; trigRDirty = true; }
  trigInit = true;
}
#endif

// ============================================================================
//  BUZZER (bloklamayan ton dizisi çalıcı)
// ============================================================================
void applyBuzzerNote() {
  uint16_t f = bzSeq[bzIdx].f;
  ledcWriteTone(BUZZER_CH, f);           // f=0 -> sessiz
}

void startBuzzer(int mode, bool hold) {
  bzSeq = BZ_SEQ[mode];
  bzLen = BZ_LEN[mode];
  bzIdx = 0;
  bzNoteStart = millis();
  bzPlaying = true;
  bzHold = hold;
  applyBuzzerNote();
}

void stopBuzzer() {
  bzPlaying = false;
  bzHold = false;
  ledcWriteTone(BUZZER_CH, 0);
}

void updateBuzzer(unsigned long now) {
  if (!bzPlaying) return;
  if (now - bzNoteStart >= bzSeq[bzIdx].d) {
    bzIdx++;
    if (bzIdx >= bzLen) {                 // dizi bitti
      if (bzHold) { bzIdx = 0; bzNoteStart = now; applyBuzzerNote(); return; }  // tutuluyorsa döngü
      bzPlaying = false;
      ledcWriteTone(BUZZER_CH, 0);
      return;
    }
    bzNoteStart = now;
    applyBuzzerNote();
  }
}

// ----------------------------------------------------------------------------
//  YARDIMCILAR
// ----------------------------------------------------------------------------
void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < NUMPIXELS; i++) pixels.setPixelColor(i, pixels.Color(r, g, b));
  pixels.show();
}

uint8_t triWave(unsigned long now, unsigned long periodMs) {
  unsigned long t = now % periodMs;
  unsigned long half = periodMs / 2;
  if (t < half) return (uint8_t)((t * 255) / half);
  return (uint8_t)(((periodMs - t) * 255) / half);
}
