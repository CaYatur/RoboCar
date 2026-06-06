# RoboHockey — CaYa Car Controller

ESP32 tabanlı, **Wi-Fi (UDP)** üzerinden kontrol edilen robot araç ve onun **Android** kumanda uygulaması. Tank tipi sürüş, esnek kumanda seçenekleri (joystick / oklu / her yöne joystick), yazılımsal motor kalibrasyonu ve pil telemetrisi sunar.

> **cayadev.com** tarafından geliştirildi.

## ✨ Özellikler

- 📶 **Wi-Fi (UDP) kontrol** — ESP32 bir erişim noktası açar, telefon doğrudan bağlanır (40 ms'de bir komut).
- 🎮 **Esnek kumanda** — sol ve sağ taraf bağımsız seçilir: **Joystick**, **Oklu (D-pad)** ve sağ tarafta **Her Yön** (tek çubukla ileri/geri + dönüş). Karışık kullanılabilir (ör. sol oklu + sağ joystick).
- ⚙️ **Hız ayarı** — Max Hız ve Dönüş Hızı kaydırıcıları.
- 🧭 **Düz gitme (Trim)** — zayıf/güçlü tarafı yazılımla eşitleyerek aracı düz sürme.
- 🛑 **Aktif fren** — durunca iki motora eşzamanlı kısa-devre fren; durma anındaki sürüklenmeyi azaltır.
- 🚀 **Yumuşak başlangıç (soft-start)** — kalkışta akım sıçramasını azaltır, brownout/reset riskini düşürür.
- 🔋 **Pil telemetrisi** — ADC + voltaj bölücü ile pil voltajı/yüzdesi (isteğe bağlı).
- 💾 **Kalıcı ayarlar** — motor pinleri, yön ve pil ayarları ESP32 NVS'ye yazılır; koddan değil **uygulamadan** değiştirilebilir.
- 🛡️ **Failsafe** — 1 saniye komut gelmezse motorlar otomatik durur.

## 📁 Proje Yapısı

```
RoboHockey/
├── Android/                              # Android kumanda uygulaması (saf Java, tek Activity)
│   ├── app/src/main/java/com/cayadev/carcontroller/MainActivity.java
│   └── build_apk.ps1                     # Gradle'sız manuel APK derleme scripti
└── RoboHockeyRobot/
    └── RobotCode/RobotCode.ino           # ESP32 firmware (Arduino)
```

## 🔧 Donanım

- ESP32 kartı (geliştirme **ESP32-C6** ile yapıldı; pinler ayarlanabilir)
- **TB6612FNG** çift DC motor sürücü
- 2 × DC motor (tank sürüş)
- **2S Li-ion/LiPo** pil (+ ESP için uygun 5V regülatör/buck)
- 3 × WS2812 / NeoPixel LED (durum göstergesi)
- *(Opsiyonel)* Pil ölçümü için voltaj bölücü → boş bir ADC pini

### Varsayılan pinler

| İşlev | Pin |
|------|-----|
| Sol PWMA | 7 |
| Sol AIN1 / AIN2 | 6 / 4 |
| Sağ PWMB | 0 |
| Sağ BIN1 / BIN2 | 1 / 2 |
| STBY | 3 |
| NeoPixel LED | 8 |
| Pil ADC *(ops.)* | 5 |

Pinler uygulamadaki **Motor** menüsünden değiştirilip araca kalıcı kaydedilebilir.

## 🚀 Kurulum

### ESP32 (firmware)
1. Arduino IDE'ye ESP32 kart paketini kur.
2. **Adafruit NeoPixel** kütüphanesini ekle.
3. `RoboHockeyRobot/RobotCode/RobotCode.ino` dosyasını kartına yükle.

### Android (uygulama)
Gradle gerektirmeyen manuel script ile derlenir (Android SDK + JDK gerekli):

```powershell
cd Android
./build_apk.ps1
```

Çıktı: `Android/app/build/outputs/apk/debug/CaYaCar-debug.apk` — telefona kurun.
(minSdk 23, compileSdk 35)

## 🎯 Kullanım

1. Telefonu robotun yaydığı Wi-Fi ağına bağla (varsayılan **`Kozalabb_Robot`** / şifre `123456789`).
2. Android "internet yok, bağlı kalınsın mı?" sorarsa **bağlı kal** de (yoksa komutlar mobil veriye kaçar).
3. Uygulamada **Ayarlar** → Robot IP `192.168.4.1`, UDP Port `8888`.
4. Sür! Araç düz gitmiyorsa **Motor → Trim**, pili görmek için **Motor → Pil** alanlarını ayarla.

## 📡 UDP Protokolü

| Mesaj | Yön | Açıklama |
|------|-----|----------|
| `x,y` | App → ESP | Sürüş komutu (ham joystick, -950..950) |
| `CFG?` / `CFG,...` | App ↔ ESP | Motor ayarlarını oku / yaz |
| `BATT?` / `BATT,mv,yüzde` | App ↔ ESP | Pil durumu sorgusu / yanıtı |
| `BCFG,pin,bölücü,min,max` | App → ESP | Pil ölçüm ayarı |

## 🔒 Güvenlik Notu

`RobotCode.ino` içindeki erişim noktası **SSID ve şifresini** (`ssid`, `password`) kendine göre değiştirmen önerilir.

## 📄 Lisans

[MIT](LICENSE) © 2026 **cayadev.com**
