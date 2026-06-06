#include <WiFi.h>
#include <WiFiUDP.h>
#include <Adafruit_NeoPixel.h>
#include <Preferences.h>

// --- AP SETTINGS ---
const char* ssid = "CaYaDev_Robot";
const char* password = "123456789";

// --- UDP SETTINGS ---
WiFiUDP udp;
unsigned int localUdpPort = 8888;
char incomingPacket[255];

// --- GLOBAL DEĞİŞKENLER ---
unsigned long sonPaketZamani = 0;
const unsigned long failsafeSuresi = 1000;

// --- YUMUŞAK BAŞLANGIÇ (SOFT-START) ---
// Motor anında tam güce geçince yüksek akım çeker, gerilim düşer ve ESP brownout
// resetine girip Wi-Fi'yi düşürür. Uygulanan hızı hedefe kademeli yaklaştırarak
// bu akım sıçramasını azaltırız.
int hedefSol = 0, hedefSag = 0;       // istenen hız (-255..255)
int suanSol = 0, suanSag = 0;         // motora gerçekten uygulanan hız
unsigned long sonRampZamani = 0;
const int rampAdim = 12;              // her adımdaki maksimum değişim
const unsigned long rampAraligi = 3;  // ms (0->255 ~ 64 ms)

// --- LED PINS ---
#define LED_PIN        8
#define NUMPIXELS       3
Adafruit_NeoPixel pixels(NUMPIXELS, LED_PIN, NEO_GRB + NEO_KHZ800);

const int pwmFreq = 5000;
const int pwmResolution = 8;

// --- MOTOR AYARLARI (Kalıcı / NVS) ---
// Bu ayarlar uygulamadan "CFG,..." paketiyle değiştirilebilir ve
// ESP32'nin kalıcı hafızasına (NVS) kaydedilir. Böylece pinler yanlışsa
// ya da motorlar ters dönüyorsa yeniden kod yüklemeden düzeltilebilir.
Preferences prefs;

struct MotorConfig {
  int pwma, ain1, ain2;   // Sol motor (Motor A) pinleri
  int pwmb, bin1, bin2;   // Sağ motor (Motor B) pinleri
  int stby;               // TB6612 STBY pini
  int invertLeft;         // 0/1 - sol motoru yazılımsal ters çevir
  int invertRight;        // 0/1 - sağ motoru yazılımsal ters çevir
  int swap;               // 0/1 - sol/sağ motorları değiştir
  int deadzone;           // ham joystick titreşim eşiği
  // --- PİL ÖLÇÜMÜ ---
  int battPin;            // ADC pini (-1 = kapalı). WiFi açıkken ADC1 pini olmalı!
  int battDivX100;        // voltaj bölücü oranı x100 (örn 200 = 2.00x)
  int battMinMv;          // boş pil voltajı (mV, terminal) - %0
  int battMaxMv;          // dolu pil voltajı (mV, terminal) - %100
};

MotorConfig cfg;

// Daha önce PWM bağlanmış pinleri takip et (pin değişince ayırmak için)
int attachedPwmA = -1;
int attachedPwmB = -1;

// Bir pinin geçerli olup olmadığını kontrol et (kazara cihazı kilitlememek için)
bool gecerliPin(int p) {
  return p >= 0 && p <= 48;
}

void loadConfig() {
  prefs.begin("motorcfg", true);  // salt okunur
  // Varsayılanlar = eski kodun sabit değerleri.
  // invertRight varsayılan 1: eski kod sagMotorHiz'i ters çeviriyordu.
  cfg.pwma        = prefs.getInt("pwma", 7);
  cfg.ain1        = prefs.getInt("ain1", 6);
  cfg.ain2        = prefs.getInt("ain2", 4);
  cfg.pwmb        = prefs.getInt("pwmb", 0);
  cfg.bin1        = prefs.getInt("bin1", 1);
  cfg.bin2        = prefs.getInt("bin2", 2);
  cfg.stby        = prefs.getInt("stby", 3);
  cfg.invertLeft  = prefs.getInt("invL", 0);
  cfg.invertRight = prefs.getInt("invR", 1);
  cfg.swap        = prefs.getInt("swap", 0);
  cfg.deadzone    = prefs.getInt("dz", 100);
  cfg.battPin     = prefs.getInt("bpin", -1);     // varsayılan: pil ölçümü kapalı
  cfg.battDivX100 = prefs.getInt("bdiv", 200);    // 2.00x bölücü
  cfg.battMinMv   = prefs.getInt("bmin", 3000);   // 1S Li-ion boş
  cfg.battMaxMv   = prefs.getInt("bmax", 4200);   // 1S Li-ion dolu
  prefs.end();
}

void saveConfig() {
  prefs.begin("motorcfg", false);  // yazılabilir
  prefs.putInt("pwma", cfg.pwma);
  prefs.putInt("ain1", cfg.ain1);
  prefs.putInt("ain2", cfg.ain2);
  prefs.putInt("pwmb", cfg.pwmb);
  prefs.putInt("bin1", cfg.bin1);
  prefs.putInt("bin2", cfg.bin2);
  prefs.putInt("stby", cfg.stby);
  prefs.putInt("invL", cfg.invertLeft);
  prefs.putInt("invR", cfg.invertRight);
  prefs.putInt("swap", cfg.swap);
  prefs.putInt("dz", cfg.deadzone);
  prefs.putInt("bpin", cfg.battPin);
  prefs.putInt("bdiv", cfg.battDivX100);
  prefs.putInt("bmin", cfg.battMinMv);
  prefs.putInt("bmax", cfg.battMaxMv);
  prefs.end();
}

void applyMotorPins() {
  // Önceki PWM bağlantılarını ayır ki pin değiştiğinde çakışma olmasın
  if (attachedPwmA >= 0) ledcDetach(attachedPwmA);
  if (attachedPwmB >= 0) ledcDetach(attachedPwmB);

  pinMode(cfg.ain1, OUTPUT); pinMode(cfg.ain2, OUTPUT);
  pinMode(cfg.bin1, OUTPUT); pinMode(cfg.bin2, OUTPUT);
  pinMode(cfg.stby, OUTPUT);

  ledcAttach(cfg.pwma, pwmFreq, pwmResolution);
  ledcAttach(cfg.pwmb, pwmFreq, pwmResolution);
  attachedPwmA = cfg.pwma;
  attachedPwmB = cfg.pwmb;

  digitalWrite(cfg.stby, HIGH);  // sürücüyü etkinleştir
}

void setup() {
  Serial.begin(115200);

  loadConfig();
  applyMotorPins();

  pixels.begin();
  pixels.setBrightness(60);
  setLedColor(0, 0, 255); // Başlangıçta Mavi

  // --- Wİ-Fİ HAFIZA TEMİZLİĞİ VE BAŞLATMA ---
  WiFi.disconnect(true);      // Eski kayıtlı ağ bağlantılarını temizler
  WiFi.persistent(false);     // Kalıcı hafıza modunu kapatır (kodun güncel kalmasını sağlar)
  WiFi.mode(WIFI_AP);         // Cihazı açıkça AP moduna alır

  WiFi.softAP(ssid, password);
  udp.begin(localUdpPort);
  Serial.println("CaYaDev Tank Surus Modu Aktif...");

  sonPaketZamani = millis();
}

void loop() {
  int packetSize = udp.parsePacket();
  if (packetSize) {
    int len = udp.read(incomingPacket, 255);
    if (len > 0) incomingPacket[len] = 0;

    String veri = String(incomingPacket);
    veri.trim();

    if (veri.startsWith("CFG?")) {
      // Ayar sorgusu: mevcut yapılandırmayı gönderene geri yolla
      sendConfig(udp.remoteIP(), udp.remotePort());
    } else if (veri.startsWith("CFG,")) {
      // Ayar yazma: yapılandırmayı çöz, kaydet, uygula ve onay yolla
      if (parseConfig(veri)) {
        saveConfig();
        applyMotorPins();
        sendConfig(udp.remoteIP(), udp.remotePort());  // güncel hali onay olarak
      }
      // Ayar paketi sürüş zaman sayacını sıfırlamasın; motorları durdurmasın
    } else if (veri.startsWith("BATT?")) {
      // Pil sorgusu: anlık voltaj ve yüzdeyi gönderene yolla
      sendBattery(udp.remoteIP(), udp.remotePort());
    } else if (veri.startsWith("BCFG,")) {
      // Pil ayarı: "BCFG,pin,divX100,minMv,maxMv" çöz, kaydet ve okunan değeri onay yolla
      if (parseBattConfig(veri)) {
        saveConfig();
        sendBattery(udp.remoteIP(), udp.remotePort());
      }
      // Pil ayar paketi de sürüş sayacını etkilemesin
    } else {
      // Sürüş paketi: "x,y"
      sonPaketZamani = millis();
      int virgulIndex = veri.indexOf(',');
      if (virgulIndex != -1) {
        String xStr = veri.substring(0, virgulIndex);
        String yStr = veri.substring(virgulIndex + 1);

        int joystickX = xStr.toInt(); // Sol Motorun ham değeri
        int joystickY = yStr.toInt(); // Sağ Motorun ham değeri

        // Titreşim engelleme (Deadzone) - ayardan
        if (abs(joystickX) < cfg.deadzone) joystickX = 0;
        if (abs(joystickY) < cfg.deadzone) joystickY = 0;

        // Hızları map etme (-255 ile 255 arası)
        int solMotorHiz = map(joystickX, -950, 950, -255, 255);
        int sagMotorHiz = map(joystickY, -950, 950, -255, 255);

        // --- AYARA GÖRE YÖN/TAKAS DÜZELTMELERİ ---
        if (cfg.swap) {
          int t = solMotorHiz; solMotorHiz = sagMotorHiz; sagMotorHiz = t;
        }
        if (cfg.invertLeft)  solMotorHiz = -solMotorHiz;
        if (cfg.invertRight) sagMotorHiz = -sagMotorHiz;

        // Hedefi belirle; gerçek sürüş aşağıdaki yumuşak başlangıç döngüsünde yapılır
        hedefSol = solMotorHiz;
        hedefSag = sagMotorHiz;
      }
    }
  }

  // --- GÜVENLİK KONTROLÜ (FAILSAFE) ---
  bool failsafe = (millis() - sonPaketZamani > failsafeSuresi);
  if (failsafe) {
    hedefSol = 0;
    hedefSag = 0;
  }

  // --- YUMUŞAK BAŞLANGIÇ: uygulanan hızı hedefe kademeli yaklaştır ---
  if (millis() - sonRampZamani >= rampAraligi) {
    sonRampZamani = millis();
    suanSol = rampTowards(suanSol, hedefSol, rampAdim);
    suanSag = rampTowards(suanSag, hedefSag, rampAdim);
    robotSur(suanSol, suanSag);
  }

  if (failsafe) {
    setLedColor(255, 0, 0);  // bağlantı yok: kırmızı
  }
}

// Bir değeri hedefe doğru en fazla 'step' kadar yaklaştırır
int rampTowards(int cur, int target, int step) {
  if (cur < target) {
    cur += step;
    if (cur > target) cur = target;
  } else if (cur > target) {
    cur -= step;
    if (cur < target) cur = target;
  }
  return cur;
}

// "CFG,invL,invR,swap,dz,pwma,ain1,ain2,pwmb,bin1,bin2,stby" çöz
bool parseConfig(const String& veri) {
  int vals[11];
  int idx = 0;
  int start = veri.indexOf(',') + 1;  // ilk "CFG"den sonrası
  if (start <= 0) return false;

  while (idx < 11 && start > 0 && start <= (int)veri.length()) {
    int comma = veri.indexOf(',', start);
    String token = (comma == -1) ? veri.substring(start) : veri.substring(start, comma);
    token.trim();
    vals[idx++] = token.toInt();
    if (comma == -1) break;
    start = comma + 1;
  }

  if (idx < 11) return false;  // eksik alan -> reddet

  // Pin geçerlilik kontrolü; geçersizse cihazı bozmamak için reddet
  int pinler[7] = { vals[4], vals[5], vals[6], vals[7], vals[8], vals[9], vals[10] };
  for (int i = 0; i < 7; i++) {
    if (!gecerliPin(pinler[i])) return false;
  }

  cfg.invertLeft  = vals[0] ? 1 : 0;
  cfg.invertRight = vals[1] ? 1 : 0;
  cfg.swap        = vals[2] ? 1 : 0;
  cfg.deadzone    = (vals[3] < 0) ? 0 : (vals[3] > 950 ? 950 : vals[3]);
  cfg.pwma = vals[4];  cfg.ain1 = vals[5];  cfg.ain2 = vals[6];
  cfg.pwmb = vals[7];  cfg.bin1 = vals[8];  cfg.bin2 = vals[9];
  cfg.stby = vals[10];
  return true;
}

void sendConfig(IPAddress ip, uint16_t port) {
  String msg = "CFG,";
  msg += cfg.invertLeft;  msg += ",";
  msg += cfg.invertRight; msg += ",";
  msg += cfg.swap;        msg += ",";
  msg += cfg.deadzone;    msg += ",";
  msg += cfg.pwma; msg += ","; msg += cfg.ain1; msg += ","; msg += cfg.ain2; msg += ",";
  msg += cfg.pwmb; msg += ","; msg += cfg.bin1; msg += ","; msg += cfg.bin2; msg += ",";
  msg += cfg.stby;

  udp.beginPacket(ip, port);
  udp.print(msg);
  udp.endPacket();
}

// "BCFG,pin,divX100,minMv,maxMv" çöz
bool parseBattConfig(const String& veri) {
  int vals[4];
  int idx = 0;
  int start = veri.indexOf(',') + 1;  // "BCFG"den sonrası
  if (start <= 0) return false;

  while (idx < 4 && start > 0 && start <= (int)veri.length()) {
    int comma = veri.indexOf(',', start);
    String token = (comma == -1) ? veri.substring(start) : veri.substring(start, comma);
    token.trim();
    vals[idx++] = token.toInt();
    if (comma == -1) break;
    start = comma + 1;
  }

  if (idx < 4) return false;  // eksik alan -> reddet

  // pin -1 (kapalı) ya da geçerli bir pin olabilir
  if (vals[0] != -1 && !gecerliPin(vals[0])) return false;
  if (vals[1] <= 0) return false;            // bölücü oranı pozitif olmalı
  if (vals[3] <= vals[2]) return false;      // max > min olmalı

  cfg.battPin     = vals[0];
  cfg.battDivX100 = vals[1];
  cfg.battMinMv   = vals[2];
  cfg.battMaxMv   = vals[3];
  return true;
}

// Pil terminal voltajını mV cinsinden oku (-1 = ölçüm kapalı)
int readBatteryMv() {
  if (cfg.battPin < 0) return -1;
  long sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += analogReadMilliVolts(cfg.battPin);  // ADC kalibrasyonlu, pin başına mV
  }
  int adcMv = sum / 8;
  return (int)((long)adcMv * cfg.battDivX100 / 100);
}

// Voltajı yüzdeye çevir (-1 = bilinmiyor)
int batteryPercent(int battMv) {
  if (battMv < 0) return -1;
  if (cfg.battMaxMv <= cfg.battMinMv) return -1;
  long pct = (long)(battMv - cfg.battMinMv) * 100 / (cfg.battMaxMv - cfg.battMinMv);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int)pct;
}

void sendBattery(IPAddress ip, uint16_t port) {
  int mv = readBatteryMv();
  int pct = batteryPercent(mv);
  String msg = "BATT,";
  msg += mv;   msg += ",";
  msg += pct;

  udp.beginPacket(ip, port);
  udp.print(msg);
  udp.endPacket();
}

// --- SÜRÜŞ VE LED FONKSİYONU ---
void robotSur(int solHiz, int sagHiz) {
  // LED Renkleri (Basit Durum Bildirimi)
  if (solHiz == 0 && sagHiz == 0) {
    setLedColor(0, 0, 255); // Dururken Mavi
  } else if (solHiz > 50 && sagHiz > 50) {
    setLedColor(0, 255, 0); // İleri giderken Yeşil
  } else if (solHiz < -50 && sagHiz < -50) {
    setLedColor(255, 0, 0); // Geri giderken Kırmızı
  } else {
    setLedColor(255, 150, 0); // Dönüşlerde Sarı
  }

  // --- SOL MOTOR (Motor A) ---
  if (solHiz == 0) {
    // Aktif kısa-devre fren (TB6612: IN1=IN2=HIGH). Her iki tarafa aynı anda
    // aynı fren komutu verilir; böylece durunca tek taraf sürüklenip dönmez.
    digitalWrite(cfg.ain1, HIGH);
    digitalWrite(cfg.ain2, HIGH);
    ledcWrite(cfg.pwma, 0);
  } else {
    ledcWrite(cfg.pwma, abs(solHiz));
    if (solHiz > 0) {
      digitalWrite(cfg.ain1, HIGH);
      digitalWrite(cfg.ain2, LOW);
    } else {
      digitalWrite(cfg.ain1, LOW);
      digitalWrite(cfg.ain2, HIGH);
    }
  }

  // --- SAĞ MOTOR (Motor B) ---
  if (sagHiz == 0) {
    digitalWrite(cfg.bin1, HIGH);
    digitalWrite(cfg.bin2, HIGH);
    ledcWrite(cfg.pwmb, 0);
  } else {
    ledcWrite(cfg.pwmb, abs(sagHiz));
    if (sagHiz > 0) {
      digitalWrite(cfg.bin1, HIGH);
      digitalWrite(cfg.bin2, LOW);
    } else {
      digitalWrite(cfg.bin1, LOW);
      digitalWrite(cfg.bin2, HIGH);
    }
  }
}

void setLedColor(int r, int g, int b) {
  for(int i = 0; i < NUMPIXELS; i++) { pixels.setPixelColor(i, pixels.Color(r, g, b)); }
  pixels.show();
}
