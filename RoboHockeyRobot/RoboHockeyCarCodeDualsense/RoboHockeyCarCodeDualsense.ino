/* ============================================================================
   CaYaDev RoboHockey - DualSense (PS5) + DualShock4 (PS4) Doğrudan Bluetooth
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
   DUALSHOCK4 (PS4): Aynı kodla bağlanır. Bağlantıda kumanda tipi algılanır.
   DS4'te adaptive trigger, mic-LED ve player-LED YOKTUR -> bu çıkışlar otomatik
   atlanır; lightbar + rumble + sürüş + buzzer DS4'te de tam çalışır. DualSense
   (DS5) davranışı HİÇ değişmez.
   DONANIM UYARISI: GPIO12 (LEFT_MOTOR_EN) strapping pin.
   ============================================================================ */

#include <Bluepad32.h>
#include <Adafruit_NeoPixel.h>
#include <Preferences.h>   // NVS: hız/dönüş limiti kalıcı kaydı
#include <esp_system.h>    // esp_reset_reason: brownout teşhisi
#include <string.h>

// Çekirdek BT fonksiyonları (lightbar/rumble/player/trigger) + run loop zamanlama
extern "C" {
  #include <btstack_run_loop.h>
  #include <gap.h>                       // gap_set_link_supervision_timeout (hızlı kopuş algılama)
  #include <hci.h>                       // hci_send_cmd / hci_can_send_command_packet_now
  #include <hci_cmd.h>                   // hci_write_link_supervision_timeout komut şablonu
  #include <uni_hid_device.h>
  #include <uni_utils.h>                 // uni_crc32_le: DS5 raporu için Bluepad32'nin KENDİ CRC'si
  #include <parser/uni_hid_parser_ds5.h>
  #include <parser/uni_hid_parser_ds4.h>  // DualShock4: lightbar + rumble (DS5 dışı uyumluluk)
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
const int LIMIT_MIN     = 40;
const int LIMIT_MAX     = 255;
const int LIMIT_STEP    = 16;

// BOOST (○) maksimum hızı — KODDAN ayarla (90..255). Boost SADECE hızı artırır;
// titreşim, tetik ve mod R2 (ileri) ile BİREBİR AYNIDIR.
int boostLimit = 255;

// Ayarlanabilir dönüş (direksiyon) hızı (D-pad ←/→)
int steerLimit          = 60;
const int STEER_MIN     = 40;
const int STEER_LIM_MAX = 255;
const int STEER_STEP    = 16;

// ----------------------------------------------------------------------------
//  KALICI AYAR KAYDI (NVS / Preferences)
//  speedLimit + steerLimit kapat-aç'ta korunur. BUILD_TAG her derlemede değişir
//  (__DATE__/__TIME__); kayıtlı etiket tutmuyorsa kod YENİ YÜKLENMİŞ demektir ->
//  ayarlar koddaki varsayılanlara döner. Yazma, ayar bittikten 1.5sn sonra
//  TEK SEFER yapılır (NVS aşınmasını ve sürüş sırasında bloklamayı önler).
// ----------------------------------------------------------------------------
Preferences prefs;
const char* BUILD_TAG = __DATE__ " " __TIME__;
bool settingsDirty = false;
const unsigned long SETTINGS_SAVE_DELAY_MS = 1500;

// ----------------------------------------------------------------------------
//  HIZLI KOPUŞ ALGILAMA (brownout/reset sonrası yeniden bağlanma)
//  BT link supervision timeout varsayılanı 20 SANİYEDİR: ESP32 brownout'la
//  resetlenince kumanda 20sn boyunca kendini "bağlı" sanır; bu sürede PS tuşu
//  işe yaramaz ve kullanıcı kolu kapat-aç yapmak zorunda kalır. 2.5sn'ye
//  indirince kumanda kopuşu hemen fark eder ve (DS4/DS5 davranışı) eşleşme
//  anahtarı NVS'te durduğundan kendiliğinden / tek PS basışıyla geri bağlanır.
//  Ek güvenlik: kumanda taraflı kopuşta da motorlar 20sn değil 2.5sn'de durur.
//  Komut yalnız master rolünde geçer; slave kalınırsa sessizce reddedilir
//  (zarar yok, gap_ varsayılanı da ayrıca ayarlanır).
// ----------------------------------------------------------------------------
const uint16_t LINK_SV_TIMEOUT_SLOTS = 4000;   // 4000 * 0.625ms = 2.5 sn
volatile bool svTimeoutPending = false;        // bağlantı başına 1 kez gönderilir

// ----------------------------------------------------------------------------
//  DURUM
// ----------------------------------------------------------------------------
enum DriveState {
  ST_DISCONNECTED, ST_IDLE, ST_FORWARD, ST_REVERSE, ST_TURNING, ST_BOOST, ST_STALL
};
DriveState currentState = ST_DISCONNECTED;

ControllerPtr myController = nullptr;

// ----------------------------------------------------------------------------
//  BAĞLI KUMANDA TİPİ
//  DualSense (PS5): tüm özellikler. DualShock4 (PS4): yalnız lightbar + rumble.
//  Tip bağlantıda ctl->getModel() ile belirlenir. DS5'e özel çıkışlar (adaptive
//  trigger, mic-LED, player-LED) isDS5() ile koşullanır -> DS4'e DS5 raporu gitmez.
// ----------------------------------------------------------------------------
enum CtlKind { CTL_NONE = 0, CTL_DS5, CTL_DS4 };
volatile CtlKind ctlKind = CTL_NONE;
static inline bool isDS5() { return ctlKind == CTL_DS5; }

// ----------------------------------------------------------------------------
//  HEDEF ÇIKIŞLAR (loop yazar) / SON GÖNDERİLEN (callback günceller)
// ----------------------------------------------------------------------------
volatile uint8_t dLbR = 0, dLbG = 0, dLbB = 0;
uint8_t sLbR = 255, sLbG = 255, sLbB = 255;
volatile uint8_t dWeak = 0, dStrong = 0;
uint8_t sWeak = 255, sStrong = 255;
unsigned long lastRumbleSend = 0;
volatile uint8_t rumbleResend = 0;               // STOP komutunu paket kaybına karşı yineleme sayacı
// ÖNEMLİ (iki sorunun kökü):
// 1) play_dual_rumble HER çağrıda aktüatörü yeniden tetikler (ramp). Aynı değeri sık göndermek
//    ~5Hz şiddet dalgalanması yaratır -> sabit değerde TEKRAR GÖNDERME.
// 2) Boost'ta gaz tam dipte SABİTLENDİĞİ için değer değişmez -> yeniden gönderim olmaz; eğer
//    duration kısaysa komut dolar ve titreşim DURUR. ÇÖZÜM: duration'ı çok uzun tut (60sn).
//    Tek komut tüm sürüş boyunca canlı kalır; değer değişince zaten yeni komut gider.
const unsigned long RUMBLE_REFRESH_MS  = 55000;  // failsafe canlı-tutma (duration dolmadan tazele)
const unsigned long RUMBLE_DURATION_MS = 60000;  // tek komutun ömrü -> sabit gazda bile durmaz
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
volatile uint8_t micLedResend = 0;   // >0 ise mic LED raporu tekrar gönderilir (BT paket kaybına dayanıklı)
const uint8_t    MIC_LED_RESENDS = 4;
unsigned long    lastMicAssert = 0;  // sessiz mod açıkken ışığı periyodik tazeleme (güvenlik ağı)
const unsigned long MIC_ASSERT_MS = 1500;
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
    // Tip algıla: PS4 -> DualShock4 (sınırlı), diğer her şey -> DualSense yolu.
    ctlKind = (ctl->getModel() == k_eControllerType_PS4Controller) ? CTL_DS4 : CTL_DS5;
    Serial.printf("Kumanda baglandi: %s [%s]\n", ctl->getModelName().c_str(),
                  isDS5() ? "DualSense - tam ozellik" : "DualShock4 - lightbar+rumble");
    sLbR = sLbG = sLbB = 255;            // tüm çıkışları yeniden gönder
    sWeak = sStrong = 255;
    sPlayerMask = 0xFF; dPlayerMask = 0x01;
    svTimeoutPending = true;             // bu bağlantı için kısa kopuş-algılama süresi yaz
#if ENABLE_MIC_LED
    if (isDS5()) micLedResend = MIC_LED_RESENDS;   // mic LED yalnız DualSense'te
#endif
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
    ctlKind = CTL_NONE;
    svTimeoutPending = false;
    Serial.println("Kumanda baglantisi koptu. PS tusuyla yeniden baglanabilir.");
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
  delay(300);
  Serial.println();
  Serial.println("==================================================");
  Serial.println(" RoboHockey DualSense + DualShock4 FW v13");
  Serial.println(" - DualSense: tam ozellik | DualShock4: lightbar+rumble");
  Serial.println(" - R2/L2 + boost: HEPSI ayni titresim");
  Serial.println(" - boost hizi KODDAN: boostLimit (0..255)");
  Serial.printf (" - boostLimit = %d\n", boostLimit);
  Serial.println(" Bu satiri goruyorsan YENI kod yuklu demektir.");
  Serial.println("==================================================");

  // Reset sebebi (brownout teşhisi: iki araç arasındaki farkı seri monitörden gör)
  esp_reset_reason_t rr = esp_reset_reason();
  Serial.printf("Reset sebebi: %d%s\n", (int)rr,
                rr == ESP_RST_BROWNOUT ? "  *** BROWNOUT (besleme coktu!) ***" : "");

  // --- Kalıcı ayarlar (NVS): aynı yazılım sürümüyse yükle, yeni yüklemeyse sıfırla ---
  prefs.begin("robohockey", false);
  if (prefs.getString("fwtag", "") == BUILD_TAG) {
    speedLimit = constrain(prefs.getInt("speedLim", speedLimit), LIMIT_MIN, LIMIT_MAX);
    steerLimit = constrain(prefs.getInt("steerLim", steerLimit), STEER_MIN, STEER_LIM_MAX);
    Serial.printf("Kayitli ayarlar yuklendi: hiz=%d donus=%d\n", speedLimit, steerLimit);
  } else {
    prefs.clear();                       // eski sürümün kayıtlarını at, varsayılanlarla başla
    prefs.putString("fwtag", BUILD_TAG);
    prefs.putInt("speedLim", speedLimit);
    prefs.putInt("steerLim", steerLimit);
    Serial.println("Yeni yazilim yuklemesi: ayarlar varsayilana sifirlandi.");
  }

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
  BP32.enableNewBluetoothConnections(true);   // reset sonrası kumanda her zaman geri bağlanabilsin
  // BTstack varsayılan supervision timeout'u da kısalt (hci_init sonrası çağrılmalı;
  // BP32.setup() init'i yaptığı için burada güvenli). Giden bağlantıları kapsar;
  // gelen (PS tuşu) bağlantılar için ayrıca outApplyCb'de bağlantı başına HCI yazılır.
  gap_set_link_supervision_timeout(LINK_SV_TIMEOUT_SLOTS);

  Serial.println("RoboHockey hazir. DualSense veya DualShock4 kumandayi eslestir.");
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
  persistSettings(now);    // ayar değiştiyse, ayar bittikten sonra NVS'e tek yazım

  delay(5);
}

// ============================================================================
//  KUMANDA İŞLEME
// ============================================================================
void handleController(ControllerPtr ctl) {
  unsigned long now = millis();

  uint8_t dp = ctl->dpad();
  if (dp && (now - lastDpadStep > 160)) {
    int oldSpeed = speedLimit, oldSteer = steerLimit;
    if (dp & DPAD_UP)    speedLimit = min(LIMIT_MAX, speedLimit + LIMIT_STEP);
    if (dp & DPAD_DOWN)  speedLimit = max(LIMIT_MIN, speedLimit - LIMIT_STEP);
    if (dp & DPAD_RIGHT) steerLimit = min(STEER_LIM_MAX, steerLimit + STEER_STEP);
    if (dp & DPAD_LEFT)  steerLimit = max(STEER_MIN,     steerLimit - STEER_STEP);
    if (dp & (DPAD_UP | DPAD_DOWN))    { adjustMode = 1; lastAdjust = now; }  // hız
    if (dp & (DPAD_LEFT | DPAD_RIGHT)) { adjustMode = 2; lastAdjust = now; }  // dönüş
    if (oldSpeed != speedLimit || oldSteer != steerLimit) settingsDirty = true;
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
    micLedResend = MIC_LED_RESENDS;    // birkaç kez gönder -> tek paket düşse de LED kesin değişir
#endif
  }
  prevMute = mute;

  bool boost = ctl->b();               // ○ = turbo
  int  cap   = boost ? boostLimit : speedLimit;   // boost hızı ayarlanabilir (○ + D-pad ↑/↓)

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

  // ○ (boost) SADECE hızı artırır (cap). Mod/titreşim/tetik R2 (ileri) ile BİREBİR AYNI:
  // ayrı ST_BOOST durumu YOK -> boost basmak titreşim ve modu hiç değiştirmez, sadece hızlandırır.
  if (stall)                        currentState = ST_STALL;
  else if (!moving)                 currentState = ST_IDLE;
  else if (speed > MOTOR_DEADZONE)  currentState = ST_FORWARD;
  else if (speed < -MOTOR_DEADZONE) currentState = ST_REVERSE;
  else                              currentState = ST_TURNING;

  robotSur(left, right);

#if ENABLE_ADAPTIVE_TRIGGERS
  if (isDS5()) updateDesiredTriggers(currentState, fwd, rev);   // adaptive trigger yalnız DualSense
#endif
}

// ============================================================================
//  AYAR KAYDI (NVS) - D-pad ayarı bittikten 1.5sn sonra tek yazım
// ============================================================================
void persistSettings(unsigned long now) {
  if (!settingsDirty) return;
  if (now - lastAdjust < SETTINGS_SAVE_DELAY_MS) return;   // hâlâ ayarlanıyor olabilir
  prefs.putInt("speedLim", speedLimit);
  prefs.putInt("steerLim", steerLimit);
  settingsDirty = false;
  Serial.printf("Ayarlar kaydedildi: hiz=%d donus=%d\n", speedLimit, steerLimit);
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
#if ENABLE_MIC_LED
  // Güvenlik ağı: sessiz mod açıkken mic LED'i periyodik tazele (sönerse tekrar yak).
  if (isDS5() && silentMode && (now - lastMicAssert > MIC_ASSERT_MS)) {
    micLedResend = 2;
    lastMicAssert = now;
  }
#endif
  if (now - lastVis < VIS_REFRESH_MS) return;
  lastVis = now;

  uint8_t breath = triWave(now, 2200);
  uint8_t pulse  = triWave(now, 500);

  int mag = 0;
  if (myController && myController->isConnected()) {
    // Titreşim şiddeti: R2, L2 veya direksiyondan HANGİSİ büyükse o (birbirini götürmez).
    // Böylece L2 (geri/fren) titreşimi R2 (ileri) ile BİREBİR AYNI olur; boost da değiştirmez.
    int thr = map(myController->throttle(), 0, 1023, 0, 255);   // R2
    int brk = map(myController->brake(),    0, 1023, 0, 255);   // L2 //brake()
    int str = abs(map(myController->axisX(), -512, 511, -steerLimit, steerLimit));
    mag = max(max(thr, brk), str);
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
      case ST_REVERSE:      r = 255; g = 90; b = 0; break;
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

  switch (currentState) {
    case ST_IDLE:
      weak = 0; strong = 0;                              // boşta tamamen sessiz
      break;

    case ST_FORWARD:
    case ST_REVERSE:
    case ST_BOOST:
      // NORMAL + BOOST: AYNI titreşim. Harekette hafif, hıza orantılı (küçük motor ağırlıklı).
      // Boost ayrı bir "ağır motor" hissi vermez; normal hareketle aynı seviyede kalır (istenen).
      weak   = map(mag, 0, 255, 35, 120);                // hafif, hıza orantılı
      strong = map(mag, 0, 255, 0, 35);                  // ağır motor çok az
      break;

    case ST_TURNING:
      weak = map(mag, 0, steerLimit, 25, 85); strong = 0; // dönüşte sadece hafif tık
      break;

    case ST_STALL:
      weak = 80; strong = 245;                            // takılma: sert, ağır uyarı
      break;

    default:
      weak = 0; strong = 0;
      break;
  }
}

// ============================================================================
//  BTstack GÖREVİNDE çalışan ÇIKIŞ GÖNDERİCİ (her çağrıda TEK rapor)
//  Öncelik: tetikL > tetikR > lightbar > player LED > rumble
// ============================================================================
// DualSense (PS5) VEYA DualShock4 (PS4) cihazını bulur. Önce Bluepad32'nin
// algıladığı controller_type'a bakarız (klon/varyantlara dayanıklı); tutmazsa
// Sony VID + bilinen PID'lere düşeriz (DualSense Edge dahil).
static uni_hid_device_t* findController() {
  for (int i = 0; i < 4; i++) {
    uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(i);
    if (!d) continue;
    bool match = (d->controller_type == k_eControllerType_PS5Controller ||
                  d->controller_type == k_eControllerType_PS4Controller);
    if (!match && d->vendor_id == 0x054c &&
        (d->product_id == 0x0ce6 || d->product_id == 0x0df2 ||   // DualSense, DualSense Edge
         d->product_id == 0x05c4 || d->product_id == 0x09cc))    // DualShock4 v1, v2
      match = true;
    if (match) return d;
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

// --- Bluepad32 DS5 örneğinin (ds5_instance_t) parser_data içindeki BAŞ düzeni ---
// Bluepad32: get_ds5_instance(d) == (ds5_instance_t*)&d->parser_data[0].
// DualSense, BT çıkış raporlarında SIRA NUMARASINI (seq) takip eder ve sıra-dışı
// raporu YOK SAYAR. Bluepad32 her gönderimde kendi output_seq'ini artırır; bizim
// mic raporumuz ayrı sayaç kullanırsa rapor sıra-dışı kalır ve LED hiç yanmaz.
// Çözüm: Bluepad32'nin GÜNCEL output_seq değerini OKUYUP aynısını kullanmak.
// (Sadece okuruz, yazmayız: yanlış offset bile veriyi bozmaz; ayrıca tekrar
//  gönderimlerde sayaç değişmediği için paket kaybına da dayanıklı olur.)
// Aşağıdaki yapı, output_seq'in offset'ini derleyiciye doğru hesaplatmak için
// ds5_instance_t'nin yalnızca baş kısmını birebir taklit eder.
typedef struct {
  btstack_timer_source_t rumble_timer_duration;
  btstack_timer_source_t rumble_timer_delayed_start;
  uint32_t rumble_state;                // ds5_state_rumble_t (enum = 4 bayt)
  uint16_t rumble_weak_magnitude;
  uint16_t rumble_strong_magnitude;
  uint16_t rumble_duration_ms;
  uint8_t  output_seq;                  // ← ihtiyacımız olan alan
} Ds5InstanceHead;

static inline uint8_t ds5ReadOutputSeq(uni_hid_device_t* d) {
  return ((const Ds5InstanceHead*)d->parser_data)->output_seq & 0x0F;
}

void sendMicLedRaw(uni_hid_device_t* d, bool on) {
  uint8_t seq = ds5ReadOutputSeq(d);
  Ds5OutReport out;
  memset(&out, 0, sizeof(out));
  out.transaction_type = 0xA2;          // (DATA<<4)|OUTPUT
  out.report_id = 0x31;
  out.tag = 0x10;
  out.seq_tag = (uint8_t)(seq << 4);    // Bluepad32 ile AYNI sıra
  out.valid_flag1 = 0x01;               // MIC_MUTE_LED_CONTROL_ENABLE
  out.mute_button_led = on ? 1 : 0;     // 1=yanık, 0=sönük
  // CRC'yi Bluepad32'nin KENDİ fonksiyonuyla hesapla (elle yazılan sürüm farklı sonuç
  // verebilir; bu fonksiyon lightbar/rumble'da KANITLI çalışıyor).
  out.crc32 = ~uni_crc32_le(0xFFFFFFFFu, (const uint8_t*)&out, sizeof(out) - 4);
  uni_hid_device_send_intr_report(d, (uint8_t*)&out, (uint16_t)sizeof(out));

  // Teşhis: sadece durum değişince yaz (spam yok). seq 0..14 arası değişmeli.
  static int lastDbg = -1;
  if ((int)on != lastDbg) {
    Serial.printf("[MIC] LED %s gonderildi (seq=%u)\n", on ? "ON" : "off", seq);
    lastDbg = on;
  }
}
#endif  // ENABLE_MIC_LED

void outApplyCb(void* ctx) {
  outQueued = false;
  uni_hid_device_t* d = findController();
  if (!d) return;
  unsigned long now = millis();

  // Bağlantı başına 1 kez: kopuş algılama süresini 20sn'den 2.5sn'ye indir.
  // Slave roldeysek denetleyici komutu reddeder (zararsız); HCI meşgulse
  // bayrak durur ve bir sonraki çevrimde yeniden denenir.
  if (svTimeoutPending) {
    if (d->conn.handle == UNI_BT_CONN_HANDLE_INVALID) {
      svTimeoutPending = false;          // handle yok: gap_ varsayılanına bırak
    } else if (hci_can_send_command_packet_now()) {
      hci_send_cmd(&hci_write_link_supervision_timeout, d->conn.handle, LINK_SV_TIMEOUT_SLOTS);
      svTimeoutPending = false;
      Serial.println("[BT] Link supervision timeout 2.5sn yapildi (hizli kopus algilama).");
      return;
    }
  }

#if ENABLE_MIC_LED
  // mic LED ham 0x31 raporu DS5'e özgüdür; DS4'te asla gönderilmez.
  if (isDS5() && micLedResend > 0) { sendMicLedRaw(d, silentMode); micLedResend--; return; }
#endif

#if ENABLE_ADAPTIVE_TRIGGERS
  if (isDS5()) {                       // adaptive trigger yalnız DualSense
    if (trigLDirty) { ds5_set_adaptive_trigger_effect(d, UNI_ADAPTIVE_TRIGGER_TYPE_LEFT,  &dTrigL); trigLDirty = false; return; }
    if (trigRDirty) { ds5_set_adaptive_trigger_effect(d, UNI_ADAPTIVE_TRIGGER_TYPE_RIGHT, &dTrigR); trigRDirty = false; return; }
  }
#endif

  if (dLbR != sLbR || dLbG != sLbG || dLbB != sLbB) {
    if (isDS5()) uni_hid_parser_ds5_set_lightbar_color(d, dLbR, dLbG, dLbB);  // lightbar her ikisinde de var
    else         uni_hid_parser_ds4_set_lightbar_color(d, dLbR, dLbG, dLbB);
    sLbR = dLbR; sLbG = dLbG; sLbB = dLbB; return;
  }
  if (isDS5() && dPlayerMask != sPlayerMask) {     // player numara LED'leri yalnız DualSense'te
    uni_hid_parser_ds5_set_player_leds(d, dPlayerMask);
    sPlayerMask = dPlayerMask; return;
  }
  bool rumbleChanged = (dWeak != sWeak || dStrong != sStrong);
  bool rumbleRefresh = (now - lastRumbleSend >= RUMBLE_REFRESH_MS) && (dWeak > 0 || dStrong > 0);
  if (rumbleChanged || rumbleRefresh || rumbleResend > 0) {
    if (isDS5()) uni_hid_parser_ds5_play_dual_rumble(d, 0, RUMBLE_DURATION_MS, dWeak, dStrong);  // rumble her ikisinde de var
    else         uni_hid_parser_ds4_play_dual_rumble(d, 0, RUMBLE_DURATION_MS, dWeak, dStrong);
    // Değer değiştiyse: STOP (0,0) ise paket kaybına karşı yinele; değilse yinelemeyi sıfırla.
    // Aynı değerde tekrar GÖNDERME (yineleme yok) -> sabit/dalgalanmasız titreşim.
    if (rumbleChanged) rumbleResend = (dWeak == 0 && dStrong == 0) ? 3 : 0;
    else if (rumbleResend > 0) rumbleResend--;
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
      svTimeoutPending ||
#if ENABLE_MIC_LED
      (isDS5() && micLedResend > 0) ||
#endif
#if ENABLE_ADAPTIVE_TRIGGERS
      (isDS5() && (trigLDirty || trigRDirty)) ||
#endif
      (dLbR != sLbR || dLbG != sLbG || dLbB != sLbB) ||
      (isDS5() && (dPlayerMask != sPlayerMask)) ||
      (dWeak != sWeak || dStrong != sStrong) || rumbleRefresh || (rumbleResend > 0);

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
  int tb = fwd / 128;                  // 0..7: gaz derinliği -> direnç kademesi
  int bb = rev / 128;

  ds5_adaptive_trigger_effect_t off = ds5_new_adaptive_trigger_effect_off();
  ds5_adaptive_trigger_effect_t L = off, R = off;

  if (!silentMode)                     // sessiz modda her iki tetik de OFF kalır
  switch (st) {
    case ST_IDLE:
    case ST_TURNING:
      R = ds5_new_adaptive_trigger_effect_feedback(0, 2);     // rölanti: hafif yumuşak direnç
      L = ds5_new_adaptive_trigger_effect_feedback(0, 2);
      break;
    case ST_FORWARD:
      R = ds5_new_adaptive_trigger_effect_feedback(0, constrain(4 + tb, 4, 8));
      break;
    case ST_REVERSE:
      L = ds5_new_adaptive_trigger_effect_feedback(0, constrain(4 + bb, 4, 8));
      break;
    case ST_BOOST:
      // Boost tetik hissini DEĞİŞTİRMEZ: yöne göre forward/reverse ile AYNI feedback.
      if (fwd >= rev) R = ds5_new_adaptive_trigger_effect_feedback(0, constrain(4 + tb, 4, 8));  // ileri -> R2
      else            L = ds5_new_adaptive_trigger_effect_feedback(0, constrain(4 + bb, 4, 8));  // geri  -> L2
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
