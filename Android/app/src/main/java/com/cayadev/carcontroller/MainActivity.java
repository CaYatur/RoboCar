package com.cayadev.carcontroller;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.text.InputType;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public class MainActivity extends Activity {
    private static final int COLOR_BG = Color.rgb(16, 16, 20);
    private static final int COLOR_PANEL = Color.rgb(37, 37, 50);
    private static final int COLOR_TEXT_MUTED = Color.rgb(176, 176, 176);
    private static final int COLOR_ACCENT = Color.rgb(0, 168, 255);
    private static final int COLOR_BUTTON_IDLE = Color.rgb(50, 50, 64);
    private static final int COLOR_BUTTON_ACTIVE = Color.rgb(0, 120, 200);
    private static final int COLOR_BUTTON_BOOST = Color.rgb(200, 80, 40);
    private static final int MAX_MOTOR = 950;

    // Her kontrol yuvası (sol/sağ) bağımsız olabilir. JOYSTICK_OMNI = tek çubukla
    // hem ileri/geri hem dönüş (her yöne). Sol tarafta sadece JOYSTICK/DPAD kullanılır.
    private enum SideControl { JOYSTICK, JOYSTICK_OMNI, DPAD }

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ScheduledExecutorService sender = Executors.newSingleThreadScheduledExecutor();
    // Pil telemetrisi ayrı bir iş parçacığında: sürüş döngüsünü (40 ms) bloklamasın.
    private final ScheduledExecutorService telemetrySender = Executors.newSingleThreadScheduledExecutor();
    private final AtomicReference<String> lastNetworkError = new AtomicReference<>("");
    private final AtomicReference<String> batteryStatus = new AtomicReference<>("Pil: —");

    private SharedPreferences prefs;
    private UdpCarClient udpClient;
    private ConnectivityManager connectivityManager;
    private ConnectivityManager.NetworkCallback wifiCallback;

    private volatile float leftJoystickX;
    private volatile float leftJoystickY;
    private volatile float rightJoystickX;
    private volatile float rightJoystickY;
    private volatile int leftMotor;
    private volatile int rightMotor;
    private volatile int maxSpeed;
    private volatile int turnSpeed;
    private volatile float superThrottle;
    // Motor trim: zayıf/güçlü tarafı eşitlemek için her motora ayrı yüzde (0-100).
    // 100 = değişiklik yok. Araç sapıyorsa hızlı tarafı kısmak için kullanılır.
    private volatile int trimLeft;
    private volatile int trimRight;
    private SideControl leftControl = SideControl.JOYSTICK;
    private SideControl rightControl = SideControl.JOYSTICK;

    private TextView motorText;
    private TextView batteryText;
    private TextView targetText;
    private TextView speedText;
    private TextView turnSpeedText;
    private EditText ipInput;
    private EditText portInput;
    private LinearLayout settingsOverlay;
    private LinearLayout motorOverlay;
    private EditText pwmaInput;
    private EditText ain1Input;
    private EditText ain2Input;
    private EditText pwmbInput;
    private EditText bin1Input;
    private EditText bin2Input;
    private EditText stbyInput;
    private EditText deadzoneInput;
    private EditText trimLeftInput;
    private EditText trimRightInput;
    private EditText battPinInput;
    private EditText battDivInput;
    private EditText battMinInput;
    private EditText battMaxInput;
    private Button invertLeftButton;
    private Button invertRightButton;
    private Button swapButton;
    private boolean invertLeft;
    private boolean invertRight;
    private boolean swapMotors;
    private LinearLayout leftControlSlot;
    private LinearLayout rightControlSlot;
    private Button leftJoystickButton;
    private Button leftDpadButton;
    private Button rightJoystickButton;
    private Button rightOmniButton;
    private Button rightDpadButton;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        prefs = getSharedPreferences("car_settings", MODE_PRIVATE);
        maxSpeed = Math.max(0, Math.min(MAX_MOTOR, prefs.getInt("maxSpeed", MAX_MOTOR)));
        turnSpeed = Math.max(0, Math.min(MAX_MOTOR, prefs.getInt("turnSpeed", MAX_MOTOR)));
        trimLeft = Math.max(0, Math.min(100, prefs.getInt("m_trimL", 100)));
        trimRight = Math.max(0, Math.min(100, prefs.getInt("m_trimR", 100)));
        leftControl = parseSide(prefs.getString("leftControl", null), migrateLeftSide());
        rightControl = parseSide(prefs.getString("rightControl", null), migrateRightSide());
        invertLeft = prefs.getBoolean("m_invL", false);
        invertRight = prefs.getBoolean("m_invR", true);
        swapMotors = prefs.getBoolean("m_swap", false);
        udpClient = new UdpCarClient(
                prefs.getString("ip", "192.168.4.1"),
                prefs.getInt("port", 4210),
                lastNetworkError
        );

        bindSocketsToWifi();

        setContentView(buildContentView());
        refreshTargetText();
        startUdpLoop();
        startBatteryLoop();
    }

    // UDP soketlerini Wi-Fi ağına sabitle. Robotun Wi-Fi'sinde internet olmadığı için
    // bazı telefonlar (özellikle Xiaomi/MIUI) paketleri mobil veriye yönlendirip düşürür;
    // bu da "IOException / ulaşılamıyor" hatasına yol açar. Soketi Wi-Fi'ye bağlamak bunu çözer.
    private void bindSocketsToWifi() {
        try {
            connectivityManager = (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);
            if (connectivityManager == null) {
                return;
            }
            NetworkRequest request = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .build();
            wifiCallback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    udpClient.bindToNetwork(network);
                }

                @Override
                public void onLost(Network network) {
                    udpClient.bindToNetwork(null);
                }
            };
            connectivityManager.registerNetworkCallback(request, wifiCallback);
        } catch (Exception ignored) {
            // Bağlama mümkün olmasa bile uygulama yine de göndermeyi dener.
        }
    }

    @Override
    protected void onDestroy() {
        sender.shutdownNow();
        telemetrySender.shutdownNow();
        if (connectivityManager != null && wifiCallback != null) {
            try {
                connectivityManager.unregisterNetworkCallback(wifiCallback);
            } catch (Exception ignored) {
            }
        }
        if (udpClient != null) {
            udpClient.close();
        }
        super.onDestroy();
    }

    private View buildContentView() {
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(COLOR_BG);

        // ===== ANA KONTROL EKRANI =====
        LinearLayout mainColumn = new LinearLayout(this);
        mainColumn.setOrientation(LinearLayout.VERTICAL);
        mainColumn.setGravity(Gravity.CENTER_HORIZONTAL);
        mainColumn.setMotionEventSplittingEnabled(true);
        mainColumn.setPadding(dp(18), dp(12), dp(18), dp(10));
        root.addView(mainColumn, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        mainColumn.addView(header, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        ));

        LinearLayout titleBox = new LinearLayout(this);
        titleBox.setOrientation(LinearLayout.VERTICAL);
        header.addView(titleBox, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        TextView title = text("CaYa Car Controller", 24, Color.WHITE, true);
        titleBox.addView(title);

        motorText = text("Sol Motor: 0  |  Sağ Motor: 0", 15, COLOR_TEXT_MUTED, false);
        titleBox.addView(motorText);

        batteryText = text(batteryStatus.get(), 16, COLOR_ACCENT, true);
        titleBox.addView(batteryText);

        Button toggleSettings = button("⚙  Ayarlar");
        header.addView(toggleSettings, new LinearLayout.LayoutParams(dp(140), dp(48)));
        toggleSettings.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                openOverlay(settingsOverlay);
            }
        });

        Button toggleMotor = button("🔧  Motor");
        LinearLayout.LayoutParams motorButtonParams = new LinearLayout.LayoutParams(dp(140), dp(48));
        motorButtonParams.leftMargin = dp(10);
        header.addView(toggleMotor, motorButtonParams);
        toggleMotor.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                openOverlay(motorOverlay);
            }
        });

        LinearLayout modeRow = new LinearLayout(this);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        modeRow.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams modeRowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        modeRowParams.topMargin = dp(6);
        mainColumn.addView(modeRow, modeRowParams);

        // Sol ve sağ taraf bağımsız seçilir: her biri joystick ya da oklu (D-pad) olabilir,
        // karışık da olabilir (ör. sol oklu + sağ joystick).
        modeRow.addView(text("Sol:", 14, COLOR_TEXT_MUTED, false), sideLabelParams());
        leftJoystickButton = sideButton("Joystick", true, SideControl.JOYSTICK);
        leftDpadButton = sideButton("Oklu", true, SideControl.DPAD);
        modeRow.addView(leftJoystickButton, modeButtonParams());
        modeRow.addView(leftDpadButton, modeButtonParams());

        modeRow.addView(text("Sağ:", 14, COLOR_TEXT_MUTED, false), sideLabelParams());
        rightJoystickButton = sideButton("Joystick", false, SideControl.JOYSTICK);
        rightOmniButton = sideButton("Her Yön", false, SideControl.JOYSTICK_OMNI);
        rightDpadButton = sideButton("Oklu", false, SideControl.DPAD);
        modeRow.addView(rightJoystickButton, modeButtonParams());
        modeRow.addView(rightOmniButton, modeButtonParams());
        modeRow.addView(rightDpadButton, modeButtonParams());

        LinearLayout controllerRow = new LinearLayout(this);
        controllerRow.setOrientation(LinearLayout.HORIZONTAL);
        controllerRow.setGravity(Gravity.CENTER);
        controllerRow.setMotionEventSplittingEnabled(true);
        mainColumn.addView(controllerRow, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                0,
                1f
        ));

        leftControlSlot = new LinearLayout(this);
        leftControlSlot.setOrientation(LinearLayout.VERTICAL);
        leftControlSlot.setGravity(Gravity.CENTER);
        leftControlSlot.setMotionEventSplittingEnabled(true);
        controllerRow.addView(leftControlSlot, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f));

        LinearLayout center = new LinearLayout(this);
        center.setOrientation(LinearLayout.VERTICAL);
        center.setGravity(Gravity.CENTER);
        controllerRow.addView(center, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        targetText = text("", 13, Color.rgb(136, 136, 136), false);
        targetText.setGravity(Gravity.CENTER);
        center.addView(targetText, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        ));

        speedText = text(String.format(Locale.US, "Max Hız: %d", maxSpeed), 15, Color.WHITE, true);
        speedText.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams speedTextParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        speedTextParams.topMargin = dp(14);
        center.addView(speedText, speedTextParams);

        SeekBar speedBar = new SeekBar(this);
        speedBar.setMax(MAX_MOTOR);
        speedBar.setProgress(maxSpeed);
        LinearLayout.LayoutParams speedBarParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        speedBarParams.topMargin = dp(4);
        speedBarParams.leftMargin = dp(8);
        speedBarParams.rightMargin = dp(8);
        center.addView(speedBar, speedBarParams);
        speedBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                maxSpeed = progress;
                speedText.setText(String.format(Locale.US, "Max Hız: %d", progress));
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                prefs.edit().putInt("maxSpeed", seekBar.getProgress()).apply();
            }
        });

        turnSpeedText = text(String.format(Locale.US, "Dönüş Hızı: %d", turnSpeed), 15, Color.WHITE, true);
        turnSpeedText.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams turnSpeedTextParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        turnSpeedTextParams.topMargin = dp(10);
        center.addView(turnSpeedText, turnSpeedTextParams);

        SeekBar turnSpeedBar = new SeekBar(this);
        turnSpeedBar.setMax(MAX_MOTOR);
        turnSpeedBar.setProgress(turnSpeed);
        LinearLayout.LayoutParams turnSpeedBarParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        turnSpeedBarParams.topMargin = dp(4);
        turnSpeedBarParams.leftMargin = dp(8);
        turnSpeedBarParams.rightMargin = dp(8);
        center.addView(turnSpeedBar, turnSpeedBarParams);
        turnSpeedBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                turnSpeed = progress;
                turnSpeedText.setText(String.format(Locale.US, "Dönüş Hızı: %d", progress));
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                prefs.edit().putInt("turnSpeed", seekBar.getProgress()).apply();
            }
        });

        rightControlSlot = new LinearLayout(this);
        rightControlSlot.setOrientation(LinearLayout.VERTICAL);
        rightControlSlot.setGravity(Gravity.CENTER);
        rightControlSlot.setMotionEventSplittingEnabled(true);
        controllerRow.addView(rightControlSlot, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f));

        // ===== TAM-EKRAN AYRI MENÜLER (ana ekranın üstünü kaplar) =====
        settingsOverlay = buildOverlay("Bağlantı Ayarları", buildSettingsContent());
        motorOverlay = buildOverlay("Motor & Pil Ayarları", buildMotorPanel());
        root.addView(settingsOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(motorOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        populateControls();

        return root;
    }

    // Tam-ekran, kaydırılabilir bir menü oluşturur: üstte başlık + "Kapat", altında içerik.
    private LinearLayout buildOverlay(String title, View content) {
        LinearLayout overlay = new LinearLayout(this);
        overlay.setOrientation(LinearLayout.VERTICAL);
        overlay.setBackgroundColor(COLOR_BG);
        overlay.setClickable(true);   // arkadaki kontrollere dokunulmasını engelle
        overlay.setFocusable(true);
        overlay.setVisibility(View.GONE);
        overlay.setPadding(dp(22), dp(16), dp(22), dp(16));

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        overlay.addView(bar, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        bar.addView(text(title, 22, Color.WHITE, true),
                new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        Button close = button("✕  Kapat");
        close.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                closeOverlays();
            }
        });
        bar.addView(close, new LinearLayout.LayoutParams(dp(140), dp(48)));

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        scrollParams.topMargin = dp(12);
        overlay.addView(scroll, scrollParams);
        scroll.addView(content, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));

        return overlay;
    }

    private void openOverlay(View overlay) {
        closeOverlays();
        if (overlay != null) {
            overlay.setVisibility(View.VISIBLE);
            overlay.bringToFront();
        }
    }

    private void closeOverlays() {
        if (settingsOverlay != null) settingsOverlay.setVisibility(View.GONE);
        if (motorOverlay != null) motorOverlay.setVisibility(View.GONE);
    }

    @Override
    public void onBackPressed() {
        boolean settingsOpen = settingsOverlay != null && settingsOverlay.getVisibility() == View.VISIBLE;
        boolean motorOpen = motorOverlay != null && motorOverlay.getVisibility() == View.VISIBLE;
        if (settingsOpen || motorOpen) {
            closeOverlays();
        } else {
            super.onBackPressed();
        }
    }

    // Bağlantı menüsü içeriği: telefon Wi-Fi yönlendirmesi + robot IP/port.
    private View buildSettingsContent() {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);

        col.addView(text(
                "1) Telefonunu robotun yaydığı Wi-Fi ağına bağla (robot bir erişim noktası açar).\n"
                        + "2) Bağlandıktan sonra robotun IP'si genelde 192.168.4.1, port 8888'dir.\n"
                        + "Buradaki alan telefonun Wi-Fi'sini değiştirmez; sadece komutların gönderileceği "
                        + "robot adresini belirler.",
                14, COLOR_TEXT_MUTED, false));

        Button wifiBtn = button("📶  Telefonun Wi-Fi Ayarlarını Aç");
        LinearLayout.LayoutParams wifiParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(54));
        wifiParams.topMargin = dp(16);
        col.addView(wifiBtn, wifiParams);
        wifiBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startActivity(new Intent(Settings.ACTION_WIFI_SETTINGS));
            }
        });

        ipInput = editText(prefs.getString("ip", "192.168.4.1"), InputType.TYPE_CLASS_PHONE);
        portInput = editText(String.valueOf(prefs.getInt("port", 4210)), InputType.TYPE_CLASS_NUMBER);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams rowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        rowParams.topMargin = dp(18);
        col.addView(row, rowParams);
        row.addView(labeledInput("Robot IP (genelde 192.168.4.1)", ipInput), fieldParams(2f));
        row.addView(labeledInput("UDP Port (genelde 8888)", portInput), fieldParams(1f));

        Button saveButton = button("Kaydet");
        LinearLayout.LayoutParams saveParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(54));
        saveParams.topMargin = dp(20);
        col.addView(saveButton, saveParams);
        saveButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                saveSettings();
            }
        });

        return col;
    }

    private LinearLayout.LayoutParams modeButtonParams() {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(dp(92), dp(40));
        params.leftMargin = dp(6);
        return params;
    }

    private LinearLayout.LayoutParams sideLabelParams() {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.leftMargin = dp(14);
        params.rightMargin = dp(2);
        return params;
    }

    private Button sideButton(String label, final boolean isLeft, final SideControl type) {
        Button b = button(label);
        b.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (isLeft) {
                    setLeftControl(type);
                } else {
                    setRightControl(type);
                }
            }
        });
        return b;
    }

    private void setLeftControl(SideControl type) {
        leftControl = type;
        prefs.edit().putString("leftControl", type.name()).apply();
        populateControls();
    }

    private void setRightControl(SideControl type) {
        rightControl = type;
        prefs.edit().putString("rightControl", type.name()).apply();
        populateControls();
    }

    private void populateControls() {
        if (leftControlSlot == null || rightControlSlot == null) {
            return;
        }
        leftControlSlot.removeAllViews();
        rightControlSlot.removeAllViews();
        leftJoystickX = 0f;
        leftJoystickY = 0f;
        rightJoystickX = 0f;
        rightJoystickY = 0f;
        superThrottle = 0f;

        updateSideButtons();

        JoystickView.Listener leftListener = new JoystickView.Listener() {
            @Override
            public void onValueChanged(float x, float y) {
                leftJoystickX = x;
                leftJoystickY = y;
            }
        };
        JoystickView.Listener rightListener = new JoystickView.Listener() {
            @Override
            public void onValueChanged(float x, float y) {
                rightJoystickX = x;
                rightJoystickY = y;
            }
        };

        // Sol yuva = dönüş kontrolü (joystick ya da oklu, bağımsız)
        if (leftControl == SideControl.JOYSTICK) {
            leftControlSlot.addView(joystickColumn("Dönüş", 150, JoystickView.Axis.HORIZONTAL, leftListener));
        } else {
            leftControlSlot.addView(turnButtonPad());
        }

        // Sağ yuva = hareket kontrolü: düz joystick (sadece ileri/geri),
        // "Her Yön" (tek çubukla ileri/geri + dönüş) ya da oklu (D-pad).
        if (rightControl == SideControl.DPAD) {
            rightControlSlot.addView(moveButtonPad());
        } else if (rightControl == SideControl.JOYSTICK_OMNI) {
            rightControlSlot.addView(joystickColumn("Hareket (Her Yön)", 168, JoystickView.Axis.BOTH, rightListener));
        } else {
            rightControlSlot.addView(joystickColumn("Hareket", 168, JoystickView.Axis.VERTICAL, rightListener));
        }
    }

    private void updateSideButtons() {
        if (leftJoystickButton == null) {
            return;
        }
        leftJoystickButton.setBackgroundColor(leftControl == SideControl.JOYSTICK ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        leftDpadButton.setBackgroundColor(leftControl == SideControl.DPAD ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        rightJoystickButton.setBackgroundColor(rightControl == SideControl.JOYSTICK ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        rightOmniButton.setBackgroundColor(rightControl == SideControl.JOYSTICK_OMNI ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        rightDpadButton.setBackgroundColor(rightControl == SideControl.DPAD ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        leftJoystickButton.setTextColor(Color.WHITE);
        leftDpadButton.setTextColor(Color.WHITE);
        rightJoystickButton.setTextColor(Color.WHITE);
        rightOmniButton.setTextColor(Color.WHITE);
        rightDpadButton.setTextColor(Color.WHITE);
    }

    private LinearLayout turnButtonPad() {
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER);

        TextView title = text("Dönüş", 16, Color.WHITE, false);
        title.setGravity(Gravity.CENTER);
        column.addView(title);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER);
        row.setMotionEventSplittingEnabled(true);
        LinearLayout.LayoutParams rowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        rowParams.topMargin = dp(8);
        column.addView(row, rowParams);

        Button leftBtn = holdButton("◀", new HoldAction() {
            @Override public void onDown() { leftJoystickX = -1f; }
            @Override public void onUp() { leftJoystickX = 0f; }
        });
        Button rightBtn = holdButton("▶", new HoldAction() {
            @Override public void onDown() { leftJoystickX = 1f; }
            @Override public void onUp() { leftJoystickX = 0f; }
        });
        row.addView(leftBtn, padButtonParams());
        row.addView(rightBtn, padButtonParams());
        return column;
    }

    private LinearLayout moveButtonPad() {
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER);
        column.setMotionEventSplittingEnabled(true);

        TextView title = text("Hareket", 16, Color.WHITE, false);
        title.setGravity(Gravity.CENTER);
        column.addView(title);

        LinearLayout upRow = new LinearLayout(this);
        upRow.setOrientation(LinearLayout.HORIZONTAL);
        upRow.setGravity(Gravity.CENTER);
        upRow.setMotionEventSplittingEnabled(true);
        LinearLayout.LayoutParams upRowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        upRowParams.topMargin = dp(8);
        column.addView(upRow, upRowParams);

        Button upBtn = holdButton("▲", new HoldAction() {
            @Override public void onDown() { rightJoystickY = -1f; }
            @Override public void onUp() { rightJoystickY = 0f; }
        });
        Button superUpBtn = boostButton("⏫", new HoldAction() {
            @Override public void onDown() { superThrottle = 1f; }
            @Override public void onUp() { superThrottle = 0f; }
        });
        upRow.addView(upBtn, padButtonParams());
        upRow.addView(superUpBtn, padButtonParams());

        LinearLayout downRow = new LinearLayout(this);
        downRow.setOrientation(LinearLayout.HORIZONTAL);
        downRow.setGravity(Gravity.CENTER);
        downRow.setMotionEventSplittingEnabled(true);
        LinearLayout.LayoutParams downRowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        downRowParams.topMargin = dp(8);
        column.addView(downRow, downRowParams);

        Button downBtn = holdButton("▼", new HoldAction() {
            @Override public void onDown() { rightJoystickY = 1f; }
            @Override public void onUp() { rightJoystickY = 0f; }
        });
        Button superDownBtn = boostButton("⏬", new HoldAction() {
            @Override public void onDown() { superThrottle = -1f; }
            @Override public void onUp() { superThrottle = 0f; }
        });
        downRow.addView(downBtn, padButtonParams());
        downRow.addView(superDownBtn, padButtonParams());

        return column;
    }

    private LinearLayout.LayoutParams padButtonParams() {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(dp(84), dp(84));
        params.leftMargin = dp(6);
        params.rightMargin = dp(6);
        return params;
    }

    private interface HoldAction {
        void onDown();
        void onUp();
    }

    private Button holdButton(String label, final HoldAction action) {
        return makeHoldButton(label, action, COLOR_BUTTON_IDLE, COLOR_BUTTON_ACTIVE);
    }

    private Button boostButton(String label, final HoldAction action) {
        return makeHoldButton(label, action, COLOR_BUTTON_IDLE, COLOR_BUTTON_BOOST);
    }

    private Button makeHoldButton(String label, final HoldAction action, final int idleColor, final int activeColor) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextSize(28);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(idleColor);
        b.setOnTouchListener(new View.OnTouchListener() {
            @Override
            public boolean onTouch(View v, MotionEvent event) {
                int a = event.getActionMasked();
                if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN) {
                    v.setBackgroundColor(activeColor);
                    action.onDown();
                    return true;
                }
                if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL
                        || a == MotionEvent.ACTION_POINTER_UP) {
                    v.setBackgroundColor(idleColor);
                    action.onUp();
                    return true;
                }
                return false;
            }
        });
        return b;
    }

    private static SideControl parseSide(String raw, SideControl fallback) {
        if (raw == null) {
            return fallback;
        }
        try {
            return SideControl.valueOf(raw);
        } catch (IllegalArgumentException ex) {
            return fallback;
        }
    }

    // Eski tek "controlMode" ayarını yeni iki taraflı sisteme taşı:
    // CLASSIC/SPLIT -> joystick, DPAD -> oklu.
    private SideControl migrateLeftSide() {
        return "DPAD".equals(prefs.getString("controlMode", null)) ? SideControl.DPAD : SideControl.JOYSTICK;
    }

    private SideControl migrateRightSide() {
        return "DPAD".equals(prefs.getString("controlMode", null)) ? SideControl.DPAD : SideControl.JOYSTICK;
    }

    private LinearLayout joystickColumn(String label, int sizeDp, JoystickView.Axis axis, JoystickView.Listener listener) {
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER);
        column.setMotionEventSplittingEnabled(true);

        TextView title = text(label, 16, Color.WHITE, false);
        title.setGravity(Gravity.CENTER);
        column.addView(title);

        JoystickView joystick = new JoystickView(this, axis);
        joystick.setListener(listener);
        LinearLayout.LayoutParams joystickParams = new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp));
        joystickParams.topMargin = dp(8);
        column.addView(joystick, joystickParams);
        return column;
    }

    private void startUdpLoop() {
        sender.scheduleAtFixedRate(new Runnable() {
            @Override
            public void run() {
                int[] motors = calculateMotorMix(leftJoystickX, leftJoystickY, rightJoystickX, rightJoystickY, maxSpeed, turnSpeed, superThrottle);
                // Trim: zayıf/güçlü tarafı eşitle. 100 = değişiklik yok.
                leftMotor = motors[0] * trimLeft / 100;
                rightMotor = motors[1] * trimRight / 100;
                udpClient.send(leftMotor, rightMotor);

                mainHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        motorText.setText(String.format(Locale.US, "Sol Motor: %d  |  Sağ Motor: %d", leftMotor, rightMotor));
                        refreshTargetText();
                    }
                });
            }
        }, 0, 40, TimeUnit.MILLISECONDS);
    }

    private void startBatteryLoop() {
        telemetrySender.scheduleAtFixedRate(new Runnable() {
            @Override
            public void run() {
                final String status = udpClient.requestBattery();
                if (status != null) {
                    batteryStatus.set(status);
                }
                mainHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        if (batteryText != null) {
                            batteryText.setText(batteryStatus.get());
                        }
                    }
                });
            }
        }, 1000, 2000, TimeUnit.MILLISECONDS);
    }

    private void saveSettings() {
        String ip = ipInput.getText().toString().trim();
        int port;

        try {
            port = Integer.parseInt(portInput.getText().toString().trim());
            if (ip.length() == 0 || port < 1 || port > 65535) {
                throw new IllegalArgumentException("Geçersiz IP veya port");
            }
            udpClient.updateTarget(ip, port);
        } catch (Exception ex) {
            Toast.makeText(this, "IP/port geçersiz: " + ex.getMessage(), Toast.LENGTH_LONG).show();
            return;
        }

        prefs.edit()
                .putString("ip", ip)
                .putInt("port", port)
                .apply();

        refreshTargetText();
        closeOverlays();
        Toast.makeText(this, "Bağlantı ayarları kaydedildi", Toast.LENGTH_SHORT).show();
    }

    // Motor & Pil menüsünün içeriği. Tam-ekran overlay içinde, kaydırılabilir gösterilir.
    private LinearLayout buildMotorPanel() {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);

        col.addView(text(
                "Motor ters dönüyorsa \"Ters\", sol/sağ karışıksa \"Değiştir\". "
                        + "Araç düz gitmiyorsa hızlı tarafın Trim'ini düşür (ör. sağa kaçıyorsa Sol Trim'i azalt). "
                        + "Pil ölçümü için ADC pini + bölücü oranını gir (Pin -1 = kapalı). "
                        + "\"Araca Kaydet\" araca kalıcı yazar.",
                13, COLOR_TEXT_MUTED, false));

        // --- Bölüm: Motor pinleri ---
        col.addView(sectionTitle("Motor Pinleri"));
        LinearLayout pinRow = settingsRow(col);

        pwmaInput = pinField(prefs.getInt("m_pwma", 7));
        ain1Input = pinField(prefs.getInt("m_ain1", 6));
        ain2Input = pinField(prefs.getInt("m_ain2", 4));
        pwmbInput = pinField(prefs.getInt("m_pwmb", 0));
        bin1Input = pinField(prefs.getInt("m_bin1", 1));
        bin2Input = pinField(prefs.getInt("m_bin2", 2));
        stbyInput = pinField(prefs.getInt("m_stby", 3));

        pinRow.addView(labeledInput("Sol PWMA", pwmaInput), fieldParams(1f));
        pinRow.addView(labeledInput("Sol AIN1", ain1Input), fieldParams(1f));
        pinRow.addView(labeledInput("Sol AIN2", ain2Input), fieldParams(1f));
        pinRow.addView(labeledInput("Sağ PWMB", pwmbInput), fieldParams(1f));
        pinRow.addView(labeledInput("Sağ BIN1", bin1Input), fieldParams(1f));
        pinRow.addView(labeledInput("Sağ BIN2", bin2Input), fieldParams(1f));
        pinRow.addView(labeledInput("STBY", stbyInput), fieldParams(1f));

        // --- Bölüm: Sürüş ayarı (düz gitme) ---
        col.addView(sectionTitle("Sürüş Ayarı"));
        LinearLayout tuneRow = settingsRow(col);

        deadzoneInput = pinField(prefs.getInt("m_dz", 100));
        trimLeftInput = pinField(prefs.getInt("m_trimL", 100));
        trimRightInput = pinField(prefs.getInt("m_trimR", 100));

        tuneRow.addView(labeledInput("Deadzone", deadzoneInput), fieldParams(1f));
        tuneRow.addView(labeledInput("Sol Trim %", trimLeftInput), fieldParams(1f));
        tuneRow.addView(labeledInput("Sağ Trim %", trimRightInput), fieldParams(1f));

        // --- Bölüm: Pil ölçümü ---
        col.addView(sectionTitle("Pil Ölçümü"));
        LinearLayout battRow = settingsRow(col);

        battPinInput = signedField(prefs.getInt("m_bpin", -1));
        battDivInput = pinField(prefs.getInt("m_bdiv", 200));
        battMinInput = pinField(prefs.getInt("m_bmin", 3000));
        battMaxInput = pinField(prefs.getInt("m_bmax", 4200));

        battRow.addView(labeledInput("Pil Pin (-1=kapalı)", battPinInput), fieldParams(1f));
        battRow.addView(labeledInput("Bölücü x100", battDivInput), fieldParams(1f));
        battRow.addView(labeledInput("Pil Min mV", battMinInput), fieldParams(1f));
        battRow.addView(labeledInput("Pil Max mV", battMaxInput), fieldParams(1f));

        // --- Bölüm: Yön düzeltmeleri ---
        col.addView(sectionTitle("Yön Düzeltmeleri"));
        LinearLayout toggleRow = settingsRow(col);

        invertLeftButton = button("Sol Ters");
        invertLeftButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                invertLeft = !invertLeft;
                updateMotorToggleButtons();
            }
        });
        invertRightButton = button("Sağ Ters");
        invertRightButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                invertRight = !invertRight;
                updateMotorToggleButtons();
            }
        });
        swapButton = button("Sol/Sağ Değiştir");
        swapButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                swapMotors = !swapMotors;
                updateMotorToggleButtons();
            }
        });

        toggleRow.addView(invertLeftButton, toggleWeightParams(true));
        toggleRow.addView(invertRightButton, toggleWeightParams(true));
        toggleRow.addView(swapButton, toggleWeightParams(false));

        // --- Eylemler ---
        LinearLayout actionRow = settingsRow(col);

        Button readButton = button("Araçtan Oku");
        readButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                readMotorSettings();
            }
        });
        Button saveMotorButton = button("Araca Kaydet");
        saveMotorButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                saveMotorSettings();
            }
        });
        LinearLayout.LayoutParams readParams = new LinearLayout.LayoutParams(0, dp(54), 1f);
        readParams.rightMargin = dp(8);
        actionRow.addView(readButton, readParams);
        actionRow.addView(saveMotorButton, new LinearLayout.LayoutParams(0, dp(54), 1.4f));

        updateMotorToggleButtons();
        return col;
    }

    private TextView sectionTitle(String label) {
        TextView t = text(label, 14, COLOR_ACCENT, true);
        t.setPadding(0, dp(14), 0, dp(2));
        return t;
    }

    private LinearLayout.LayoutParams toggleWeightParams(boolean withRightMargin) {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0, dp(50), 1f);
        if (withRightMargin) {
            params.rightMargin = dp(8);
        }
        return params;
    }

    // Tam genişlikte yatay bir ayar satırı oluşturup verilen sütuna ekler.
    private LinearLayout settingsRow(LinearLayout parent) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(4);
        parent.addView(row, params);
        return row;
    }

    private EditText pinField(int value) {
        return editText(String.valueOf(value), InputType.TYPE_CLASS_NUMBER);
    }

    // Negatif değere izin veren sayı alanı (pil pini -1 = kapalı girilebilsin).
    private EditText signedField(int value) {
        return editText(String.valueOf(value), InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_SIGNED);
    }

    private void updateMotorToggleButtons() {
        if (invertLeftButton == null) {
            return;
        }
        invertLeftButton.setBackgroundColor(invertLeft ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        invertRightButton.setBackgroundColor(invertRight ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        swapButton.setBackgroundColor(swapMotors ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_IDLE);
        invertLeftButton.setTextColor(Color.WHITE);
        invertRightButton.setTextColor(Color.WHITE);
        swapButton.setTextColor(Color.WHITE);
    }

    private int parsePin(EditText field, int fallback) {
        try {
            int v = Integer.parseInt(field.getText().toString().trim());
            return (v < 0 || v > 48) ? fallback : v;
        } catch (NumberFormatException ex) {
            return fallback;
        }
    }

    private void saveMotorSettings() {
        int pwma = parsePin(pwmaInput, -1);
        int ain1 = parsePin(ain1Input, -1);
        int ain2 = parsePin(ain2Input, -1);
        int pwmb = parsePin(pwmbInput, -1);
        int bin1 = parsePin(bin1Input, -1);
        int bin2 = parsePin(bin2Input, -1);
        int stby = parsePin(stbyInput, -1);
        if (pwma < 0 || ain1 < 0 || ain2 < 0 || pwmb < 0 || bin1 < 0 || bin2 < 0 || stby < 0) {
            Toast.makeText(this, "Pinler 0-48 arası olmalı", Toast.LENGTH_LONG).show();
            return;
        }
        int dz = parseClamped(deadzoneInput, 100, 0, 950);

        // Trim (düz gitme): app tarafında uygulanır, araca gitmez.
        int trimL = parseClamped(trimLeftInput, 100, 0, 100);
        int trimR = parseClamped(trimRightInput, 100, 0, 100);

        // Pil ölçüm ayarları (araca BCFG ile gider).
        int battPin = parseClamped(battPinInput, -1, -1, 48);
        int battDiv = parseClamped(battDivInput, 200, 1, 100000);
        int battMin = parseClamped(battMinInput, 3000, 0, 60000);
        int battMax = parseClamped(battMaxInput, 4200, 0, 60000);
        if (battMax <= battMin) {
            Toast.makeText(this, "Pil Max mV, Min mV'den büyük olmalı", Toast.LENGTH_LONG).show();
            return;
        }

        prefs.edit()
                .putInt("m_pwma", pwma).putInt("m_ain1", ain1).putInt("m_ain2", ain2)
                .putInt("m_pwmb", pwmb).putInt("m_bin1", bin1).putInt("m_bin2", bin2)
                .putInt("m_stby", stby).putInt("m_dz", dz)
                .putInt("m_trimL", trimL).putInt("m_trimR", trimR)
                .putInt("m_bpin", battPin).putInt("m_bdiv", battDiv)
                .putInt("m_bmin", battMin).putInt("m_bmax", battMax)
                .putBoolean("m_invL", invertLeft)
                .putBoolean("m_invR", invertRight)
                .putBoolean("m_swap", swapMotors)
                .apply();

        // Trim'i anında uygula (sürüş döngüsü bu değerleri okur).
        trimLeft = trimL;
        trimRight = trimR;

        final String message = String.format(Locale.US,
                "CFG,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
                invertLeft ? 1 : 0, invertRight ? 1 : 0, swapMotors ? 1 : 0, dz,
                pwma, ain1, ain2, pwmb, bin1, bin2, stby);
        final String battMessage = String.format(Locale.US,
                "BCFG,%d,%d,%d,%d", battPin, battDiv, battMin, battMax);

        // UDP güvenilmez olduğu için birkaç kez yolla
        sender.execute(new Runnable() {
            @Override
            public void run() {
                for (int i = 0; i < 4; i++) {
                    udpClient.sendRaw(message);
                    udpClient.sendRaw(battMessage);
                    try {
                        Thread.sleep(40);
                    } catch (InterruptedException ignored) {
                        return;
                    }
                }
            }
        });

        Toast.makeText(this, "Motor ve pil ayarları araca gönderildi", Toast.LENGTH_SHORT).show();
    }

    // Bir sayı alanını oku, [min,max] aralığına kıs; geçersizse fallback döndür.
    private int parseClamped(EditText field, int fallback, int min, int max) {
        try {
            int v = Integer.parseInt(field.getText().toString().trim());
            if (v < min) return min;
            if (v > max) return max;
            return v;
        } catch (NumberFormatException ex) {
            return fallback;
        }
    }

    private void readMotorSettings() {
        Toast.makeText(this, "Araçtan okunuyor...", Toast.LENGTH_SHORT).show();
        sender.execute(new Runnable() {
            @Override
            public void run() {
                final String reply = udpClient.requestConfig();
                mainHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        if (reply == null) {
                            Toast.makeText(MainActivity.this,
                                    "Araçtan yanıt yok (bağlantıyı kontrol et)", Toast.LENGTH_LONG).show();
                            return;
                        }
                        if (applyConfigReply(reply)) {
                            Toast.makeText(MainActivity.this,
                                    "Araçtan okundu", Toast.LENGTH_SHORT).show();
                        } else {
                            Toast.makeText(MainActivity.this,
                                    "Geçersiz yanıt: " + reply, Toast.LENGTH_LONG).show();
                        }
                    }
                });
            }
        });
    }

    // "CFG,invL,invR,swap,dz,pwma,ain1,ain2,pwmb,bin1,bin2,stby" çöz ve alanları doldur
    private boolean applyConfigReply(String reply) {
        if (reply == null || !reply.startsWith("CFG,")) {
            return false;
        }
        String[] parts = reply.substring(4).split(",");
        if (parts.length < 11) {
            return false;
        }
        try {
            invertLeft = Integer.parseInt(parts[0].trim()) != 0;
            invertRight = Integer.parseInt(parts[1].trim()) != 0;
            swapMotors = Integer.parseInt(parts[2].trim()) != 0;
            deadzoneInput.setText(parts[3].trim());
            pwmaInput.setText(parts[4].trim());
            ain1Input.setText(parts[5].trim());
            ain2Input.setText(parts[6].trim());
            pwmbInput.setText(parts[7].trim());
            bin1Input.setText(parts[8].trim());
            bin2Input.setText(parts[9].trim());
            stbyInput.setText(parts[10].trim());
        } catch (NumberFormatException ex) {
            return false;
        }
        updateMotorToggleButtons();
        return true;
    }

    private void refreshTargetText() {
        if (targetText == null) {
            return;
        }

        String ip = prefs.getString("ip", "192.168.4.1");
        int port = prefs.getInt("port", 4210);
        String error = lastNetworkError.get();

        if (error == null || error.length() == 0) {
            targetText.setText(String.format(Locale.US, "Bağlantı: %s:%d", ip, port));
        } else {
            targetText.setText(String.format(Locale.US,
                    "Bağlantı: %s:%d\n⚠ Robota ulaşılamıyor — telefonu robotun Wi-Fi'sine bağla",
                    ip, port));
        }
    }

    private LinearLayout.LayoutParams fieldParams(float weight) {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, weight);
        params.rightMargin = dp(8);
        return params;
    }

    private LinearLayout labeledInput(String label, EditText input) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);

        TextView text = text(label, 12, COLOR_TEXT_MUTED, false);
        box.addView(text);
        LinearLayout.LayoutParams inputParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                dp(44)
        );
        inputParams.topMargin = dp(3);
        box.addView(input, inputParams);
        return box;
    }

    private EditText editText(String value, int inputType) {
        EditText input = new EditText(this);
        input.setText(value);
        input.setSingleLine(true);
        input.setTextSize(15);
        input.setInputType(inputType);
        input.setSelectAllOnFocus(true);
        input.setPadding(dp(8), 0, dp(8), 0);
        return input;
    }

    private Button button(String label) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextSize(14);
        return button;
    }

    private TextView text(String value, int sp, int color, boolean bold) {
        TextView text = new TextView(this);
        text.setText(value);
        text.setTextSize(sp);
        text.setTextColor(color);
        if (bold) {
            text.setTypeface(text.getTypeface(), android.graphics.Typeface.BOLD);
        }
        return text;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    public static int[] calculateMotorMix(float leftJoyX, float leftJoyY, float rightJoyX, float rightJoyY,
                                           int maxSpeed, int turnSpeed, float superThrottle) {
        final float deadZone = 0.08f;

        float throttle;
        int throttleScale;
        if (Math.abs(superThrottle) > 0.5f) {
            throttle = superThrottle > 0f ? 1f : -1f;
            throttleScale = MAX_MOTOR;
        } else {
            throttle = -deadZone(rightJoyY, deadZone);
            throttleScale = maxSpeed;
        }

        float steering = deadZone(rightJoyX, deadZone);
        float spin = deadZone(leftJoyX, deadZone);
        float turn = steering + spin;
        if (turn > 1f) turn = 1f;
        if (turn < -1f) turn = -1f;

        float leftMotor = throttle * throttleScale + turn * turnSpeed;
        float rightMotor = throttle * throttleScale - turn * turnSpeed;

        float maxValue = Math.max(Math.abs(leftMotor), Math.abs(rightMotor));
        if (maxValue > MAX_MOTOR) {
            leftMotor = leftMotor / maxValue * MAX_MOTOR;
            rightMotor = rightMotor / maxValue * MAX_MOTOR;
        }

        return new int[] { (int) leftMotor, (int) rightMotor };
    }

    private static float deadZone(float value, float deadZone) {
        return Math.abs(value) < deadZone ? 0f : value;
    }

    private static final class UdpCarClient {
        private final Object lock = new Object();
        private final AtomicReference<String> lastError;
        private DatagramSocket socket;
        private DatagramSocket telemetrySocket;  // sadece pil sorgusu için
        private InetAddress address;
        private int port;
        private Network boundNetwork;  // soketlerin sabitlendiği Wi-Fi ağı

        UdpCarClient(String ip, int port, AtomicReference<String> lastError) {
            this.lastError = lastError;
            try {
                socket = new DatagramSocket();
                telemetrySocket = new DatagramSocket();
                updateTarget(ip, port);
            } catch (Exception ex) {
                lastError.set(ex.getMessage());
            }
        }

        // Soketleri verilen Wi-Fi ağına sabitle (null = sabitlemeyi kaldır).
        void bindToNetwork(Network network) {
            synchronized (lock) {
                boundNetwork = network;
                applyBindingLocked();
            }
        }

        // lock tutulurken çağrılır: mevcut soketleri kayıtlı ağa bağlar.
        private void applyBindingLocked() {
            if (boundNetwork == null) {
                return;
            }
            try {
                if (socket != null && !socket.isClosed()) {
                    boundNetwork.bindSocket(socket);
                }
                if (telemetrySocket != null && !telemetrySocket.isClosed()) {
                    boundNetwork.bindSocket(telemetrySocket);
                }
            } catch (Exception ignored) {
                // Bağlanamazsa varsayılan rota ile gönderilmeye devam edilir.
            }
        }

        void updateTarget(String ip, int port) throws Exception {
            synchronized (lock) {
                address = InetAddress.getByName(ip);
                this.port = port;
                if (socket == null || socket.isClosed()) {
                    socket = new DatagramSocket();
                }
                applyBindingLocked();
                lastError.set("");
            }
        }

        void send(int leftMotor, int rightMotor) {
            sendRaw(leftMotor + "," + rightMotor);
        }

        void sendRaw(String message) {
            try {
                DatagramSocket localSocket;
                InetAddress localAddress;
                int localPort;
                synchronized (lock) {
                    localSocket = socket;
                    localAddress = address;
                    localPort = port;
                }

                if (localSocket == null || localAddress == null || localSocket.isClosed()) {
                    return;
                }

                byte[] data = message.getBytes(StandardCharsets.UTF_8);
                DatagramPacket packet = new DatagramPacket(data, data.length, localAddress, localPort);
                localSocket.send(packet);
                lastError.set("");
            } catch (Exception ex) {
                lastError.set(ex.getClass().getSimpleName());
            }
        }

        // "CFG?" yolla ve aracın gönderdiği "CFG,..." yanıtını bekle (zaman aşımlı).
        // Yanıt yoksa null döner. Sürüş döngüsüyle aynı sokete yazar/okur.
        String requestConfig() {
            DatagramSocket localSocket;
            synchronized (lock) {
                localSocket = socket;
            }
            if (localSocket == null || localSocket.isClosed()) {
                return null;
            }

            int previousTimeout = -1;
            try {
                previousTimeout = localSocket.getSoTimeout();
            } catch (Exception ignored) {
            }

            try {
                localSocket.setSoTimeout(250);
                long deadline = System.currentTimeMillis() + 1500;
                byte[] buffer = new byte[255];
                while (System.currentTimeMillis() < deadline) {
                    sendRaw("CFG?");
                    try {
                        DatagramPacket reply = new DatagramPacket(buffer, buffer.length);
                        localSocket.receive(reply);
                        String text = new String(reply.getData(), 0, reply.getLength(),
                                StandardCharsets.UTF_8).trim();
                        if (text.startsWith("CFG,")) {
                            return text;
                        }
                        // Beklenmeyen paket (ör. eski sürüş yankısı) -> tekrar dene
                    } catch (java.net.SocketTimeoutException timeout) {
                        // Bu turda yanıt gelmedi, tekrar yolla
                    }
                }
                return null;
            } catch (Exception ex) {
                lastError.set(ex.getClass().getSimpleName());
                return null;
            } finally {
                try {
                    localSocket.setSoTimeout(previousTimeout < 0 ? 0 : previousTimeout);
                } catch (Exception ignored) {
                }
            }
        }

        // "BATT?" yolla ve aracın "BATT,mv,pct" yanıtını bekle. Sürüş soketinden ayrı
        // bir soket kullanır; böylece sürüş döngüsünü ya da CFG okumasını bozmaz.
        // Görüntülenecek metni döndürür, yanıt yoksa null (son değer korunur).
        String requestBattery() {
            DatagramSocket localSocket;
            InetAddress localAddress;
            int localPort;
            synchronized (lock) {
                localSocket = telemetrySocket;
                localAddress = address;
                localPort = port;
            }
            if (localSocket == null || localSocket.isClosed() || localAddress == null) {
                return null;
            }

            try {
                localSocket.setSoTimeout(400);
                byte[] data = "BATT?".getBytes(StandardCharsets.UTF_8);
                localSocket.send(new DatagramPacket(data, data.length, localAddress, localPort));

                byte[] buffer = new byte[255];
                long deadline = System.currentTimeMillis() + 600;
                while (System.currentTimeMillis() < deadline) {
                    try {
                        DatagramPacket reply = new DatagramPacket(buffer, buffer.length);
                        localSocket.receive(reply);
                        String text = new String(reply.getData(), 0, reply.getLength(),
                                StandardCharsets.UTF_8).trim();
                        String parsed = parseBatteryReply(text);
                        if (parsed != null) {
                            return parsed;
                        }
                        // Beklenmeyen paket -> kalan süre boyunca dinlemeye devam
                    } catch (java.net.SocketTimeoutException timeout) {
                        return null;
                    }
                }
                return null;
            } catch (Exception ex) {
                return null;
            }
        }

        private static String parseBatteryReply(String text) {
            if (text == null || !text.startsWith("BATT,")) {
                return null;
            }
            String[] parts = text.substring(5).split(",");
            if (parts.length < 2) {
                return null;
            }
            try {
                int mv = Integer.parseInt(parts[0].trim());
                int pct = Integer.parseInt(parts[1].trim());
                if (mv < 0) {
                    return "Pil: — (kapalı)";
                }
                double volts = mv / 1000.0;
                if (pct >= 0) {
                    return String.format(Locale.US, "Pil: %.2fV  (%%%d)", volts, pct);
                }
                return String.format(Locale.US, "Pil: %.2fV", volts);
            } catch (NumberFormatException ex) {
                return null;
            }
        }

        void close() {
            synchronized (lock) {
                if (socket != null) {
                    socket.close();
                }
                if (telemetrySocket != null) {
                    telemetrySocket.close();
                }
            }
        }
    }

    public static final class JoystickView extends View {
        enum Axis { BOTH, HORIZONTAL, VERTICAL }

        interface Listener {
            void onValueChanged(float x, float y);
        }

        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Axis axis;
        private Listener listener;
        private float knobX;
        private float knobY;

        public JoystickView(Context context, Axis axis) {
            super(context);
            this.axis = axis;
            setBackgroundColor(Color.TRANSPARENT);
        }

        void setListener(Listener listener) {
            this.listener = listener;
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);

            float centerX = getWidth() / 2f;
            float centerY = getHeight() / 2f;
            float baseRadius = Math.min(getWidth(), getHeight()) / 2f;
            float knobRadius = baseRadius * 0.28f;

            paint.setStyle(Paint.Style.FILL);
            paint.setColor(COLOR_PANEL);
            canvas.drawCircle(centerX, centerY, baseRadius, paint);

            paint.setColor(Color.rgb(58, 58, 74));
            canvas.drawCircle(centerX, centerY, baseRadius * 0.72f, paint);

            paint.setColor(COLOR_ACCENT);
            canvas.drawCircle(centerX + knobX, centerY + knobY, knobRadius, paint);
        }

        @Override
        public boolean onTouchEvent(MotionEvent event) {
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN
                    || action == MotionEvent.ACTION_MOVE) {
                float centerX = getWidth() / 2f;
                float centerY = getHeight() / 2f;
                updateKnob(event.getX() - centerX, event.getY() - centerY);
                return true;
            }

            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL
                    || action == MotionEvent.ACTION_POINTER_UP) {
                knobX = 0f;
                knobY = 0f;
                notifyListener();
                invalidate();
                return true;
            }

            return true;
        }

        private void updateKnob(float x, float y) {
            float radius = Math.min(getWidth(), getHeight()) / 2f;
            float maxKnobDistance = radius * 0.62f;
            float nextX = axis == Axis.VERTICAL ? 0f : x;
            float nextY = axis == Axis.HORIZONTAL ? 0f : y;

            float distance = (float) Math.sqrt(nextX * nextX + nextY * nextY);
            if (distance > maxKnobDistance && distance > 0f) {
                nextX = nextX / distance * maxKnobDistance;
                nextY = nextY / distance * maxKnobDistance;
            }

            knobX = nextX;
            knobY = nextY;
            notifyListener();
            invalidate();
        }

        private void notifyListener() {
            if (listener == null) {
                return;
            }

            float radius = Math.min(getWidth(), getHeight()) / 2f;
            float maxKnobDistance = radius * 0.62f;
            if (maxKnobDistance <= 0f) {
                listener.onValueChanged(0f, 0f);
                return;
            }

            listener.onValueChanged(knobX / maxKnobDistance, knobY / maxKnobDistance);
        }
    }
}
