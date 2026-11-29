/*
  POPTATO FINAL
  ESP32 + ResNet50 (FastAPI)
  HX711 + 5 Servo + L298N
  LCD I2C 16x2 + RGB HW-479

  Motor DC menggunakan MCPWM
  Servo menggunakan ESP32Servo

  Indikator RGB:
  GOOD    = Hijau
  BAD     = Merah
  Standby = Mati
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include "HX711.h"
#include <driver/mcpwm.h>

// ========== WIFI & API ==========

const char *WIFI_SSID = "";
const char *WIFI_PASSWORD = "";
const char *API_ROOT = "http://192.***.*.*:8000";

// ========== LCD I2C ==========

#define LCD_SDA 16
#define LCD_SCL 17

LiquidCrystal_I2C lcd(0x27, 16, 2);

String lastLine1 = "";
String lastLine2 = "";

// ========== LED RGB HW-479 ==========

#define LED_R 13
#define LED_G 14
#define LED_B 4

// ========== HX711 ==========

#define HX_DOUT 32
#define HX_SCK 33

HX711 scale;

const float CALIBRATION_FACTOR = -1059.0f;
const float MIN_WEIGHT_G = 5.0f;
const float STABILITY_SPREAD_G = 3.0f;

// ========== MOTOR L298N ==========

#define IN1 25
#define IN2 26
#define ENA 27

// Kecepatan motor MCPWM: 0-100 persen
const float MOTOR_SPEED = 60.0f;

// ========== SERVO ==========

const int SERVO_PINS[5] = {18, 19, 21, 22, 23};

Servo servos[5];

const int REST_ANGLE = 0;
const int PUSH_ANGLE = 135;
const int SORT_REST_ANGLE = 90;
const int SORT_ACTIVE_ANGLES[4] = {165, 15, 165, 15};
const int SERVO_STEP_MS = 25; // Khusus servo 1, pelan
const unsigned long SORT_SETTLE_MS = 400;

// ========== TIMING KONVEYOR ==========

const unsigned long TIME_TO_SERVO_MS[4] = {
  1000, 2000, 3000, 4000
};

const unsigned long TIME_TO_REJECT_MS = 6500;
const unsigned long CONVEYOR_EXTRA_MS = 1000;

// ========== STATUS SISTEM ==========

String lastExecutedId = "";

bool waitingForEmpty = false;

unsigned long lastPollMs = 0;

const unsigned long POLL_MS = 1000;

// ====================================
// FUNGSI LED RGB
// ====================================

void rgbOff() {
  digitalWrite(LED_R, LOW);
  digitalWrite(LED_G, LOW);
  digitalWrite(LED_B, LOW);
}

void rgbGood() {
  digitalWrite(LED_R, LOW);
  digitalWrite(LED_G, HIGH);
  digitalWrite(LED_B, LOW);
}

void rgbBad() {
  digitalWrite(LED_R, HIGH);
  digitalWrite(LED_G, LOW);
  digitalWrite(LED_B, LOW);
}

// ====================================
// FUNGSI LCD
// ====================================

void lcdShow(String line1, String line2) {

  if (line1 == lastLine1 &&
      line2 == lastLine2) {
    return;
  }

  lastLine1 = line1;
  lastLine2 = line2;

  lcd.setCursor(0, 0);
  lcd.print("                ");
  lcd.setCursor(0, 0);
  lcd.print(line1.substring(0, 16));

  lcd.setCursor(0, 1);
  lcd.print("                ");
  lcd.setCursor(0, 1);
  lcd.print(line2.substring(0, 16));
}

// ====================================
// KATEGORI BERAT KENTANG
// ====================================

String weightCategory(float grams) {

  if (grams <= 50.0f) return "KECIL";

  if (grams <= 100.0f) return "SEDANG";

  if (grams <= 300.0f) return "BESAR";

  return "SANGAT BESAR";
}

// ====================================
// KONTROL MOTOR MCPWM
// ====================================

void motorStop() {

  mcpwm_set_signal_low(
    MCPWM_UNIT_0,
    MCPWM_TIMER_0,
    MCPWM_OPR_A
  );

  digitalWrite(IN1, LOW);

  digitalWrite(IN2, LOW);
}

void motorForward() {

  digitalWrite(IN1, HIGH);

  digitalWrite(IN2, LOW);

  mcpwm_set_duty(
    MCPWM_UNIT_0,
    MCPWM_TIMER_0,
    MCPWM_OPR_A,
    MOTOR_SPEED
  );

  mcpwm_set_duty_type(
    MCPWM_UNIT_0,
    MCPWM_TIMER_0,
    MCPWM_OPR_A,
    MCPWM_DUTY_MODE_0
  );
}

// ====================================
// GERAKAN SERVO
// ====================================

void moveSlow(int index, int fromAngle, int toAngle) {

  int direction = fromAngle <= toAngle ? 1 : -1;

  for (
    int angle = fromAngle;
    angle != toAngle;
    angle += direction
  ) {

    servos[index].write(angle);

    delay(SERVO_STEP_MS);
  }

  servos[index].write(toAngle);
}

// ====================================
// PEMBACAAN BERAT STABIL
// ====================================

bool readStableWeight(float &weight) {
  float total = 0.0f;
  float minimum = 1000000.0f;
  float maximum = -1000000.0f;
  const int JUMLAH_SAMPEL = 3;

  for (int i = 0; i < JUMLAH_SAMPEL; i++) {
    if (!scale.wait_ready_timeout(1500)) {
      Serial.println("HX711 tidak siap!");
      return false;
    }

    // Metode pembacaan sama dengan kode dummy yang berhasil.
    float v = scale.get_units(10);

    if (!isfinite(v)) {
      Serial.println("Pembacaan tidak valid!");
      return false;
    }

    total += v;

    if (v < minimum) minimum = v;

    if (v > maximum) maximum = v;

    Serial.printf("Sampel %d: %.2f gram\n", i + 1, v);

    delay(100);
  }

  weight = total / JUMLAH_SAMPEL;

  float spread = maximum - minimum;

  Serial.printf("Berat rata-rata: %.2f gram\n", weight);

  Serial.printf("Selisih pembacaan: %.2f gram\n", spread);

  if (spread > STABILITY_SPREAD_G) {
    Serial.println("Berat belum stabil!");
    return false;
  }

  Serial.println("Berat stabil!");

  return true;
}

// ====================================
// HTTP POST KE FASTAPI
// ====================================

bool httpPost(
  const String &path,
  const String &json,
  String &body
) {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClient client;

  HTTPClient http;

  http.setTimeout(2500);

  if (!http.begin(
        client,
        String(API_ROOT) + path
      )) {
    return false;
  }

  http.addHeader(
    "Content-Type",
    "application/json"
  );

  int response = http.POST(json);

  body = response > 0 ? http.getString() : "";

  Serial.printf(
    "POST %s => HTTP %d\n",
    path.c_str(),
    response
  );

  http.end();

  return response == 200;
}

// ====================================
// AMBIL HASIL CNN DARI FASTAPI
// ====================================

bool fetchPending(
  String &commandId,
  String &condition
) {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClient client;

  HTTPClient http;

  http.setTimeout(2500);

  if (!http.begin(
        client,
        String(API_ROOT) + "/hardware/perintah"
      )) {
    return false;
  }

  int code = http.GET();

  String response = code == 200
                    ? http.getString()
                    : "";

  http.end();

  if (code != 200) {
    return false;
  }

  JsonDocument doc;

  if (deserializeJson(doc, response)) {
    return false;
  }

  if (doc["perintah"].isNull()) {
    return false;
  }

  String status =
    doc["perintah"]["status"].as<String>();

  commandId =
    doc["perintah"]["id"].as<String>();

  condition =
    doc["perintah"]["kondisi_visual"].as<String>();

  if (status != "MENUNGGU_ESP32") {
    return false;
  }

  if (
    commandId.isEmpty() ||
    commandId == lastExecutedId
  ) {
    return false;
  }

  return condition == "GOOD" ||
         condition == "BAD";
}

// ====================================
// PENENTUAN SERVO BERDASARKAN BERAT
// ====================================

int sortServoIndex(float grams) {

  // Servo 2: kecil
  if (grams <= 50.0f) return 1;

  // Servo 3: sedang
  if (grams <= 100.0f) return 2;

  // Servo 4: besar
  if (grams <= 300.0f) return 3;

  // Servo 5: sangat besar
  return 4;
}

// ====================================
// SERVO PENDORONG KENTANG
// ====================================

void pushToConveyor() {

  Serial.println("Servo 1 mendorong kentang");

  moveSlow(
    0,
    REST_ANGLE,
    PUSH_ANGLE
  );

  delay(1000);

  moveSlow(
    0,
    PUSH_ANGLE,
    REST_ANGLE
  );

  delay(1000);
}

// ====================================
// PROSES SORTIR FISIK
// ====================================

void sortPhysical(
  const String &condition,
  float weight
) {

  // Tampilkan hasil pada LCD

  lcdShow(
    condition + " " + String(weight, 1) + " g",
    condition == "GOOD"
      ? weightCategory(weight)
      : "REJECT"
  );

  // Siapkan hanya servo tujuan sebelum servo 1 mendorong kentang.

  int servoIndex = -1;

  if (condition == "GOOD") {

    servoIndex = sortServoIndex(weight);

    Serial.printf(
      "Servo %d mengambil posisi sortir\n",
      servoIndex + 1
    );

    servos[servoIndex].write(
      SORT_ACTIVE_ANGLES[servoIndex - 1]
    );

    delay(SORT_SETTLE_MS);
  }

  // Servo 1 mendorong setelah servo sortir siap.

  pushToConveyor();

  // Konveyor mulai berjalan

  motorForward();

  Serial.println("Konveyor berjalan");

  // ========== KENTANG BAD ==========

  if (condition == "BAD") {

    rgbBad();

    Serial.println(
      "BAD -> wadah reject"
    );

    delay(TIME_TO_REJECT_MS);

  }

  // ========== KENTANG GOOD ==========

  else {

    rgbGood();

    Serial.printf(
      "GOOD %.2f g -> Servo %d\n",
      weight,
      servoIndex + 1
    );

    delay(
      TIME_TO_SERVO_MS[servoIndex - 1]
    );

    delay(800);

    delay(CONVEYOR_EXTRA_MS);
  }

  // Konveyor berhenti

  motorStop();

  // Hanya servo tujuan kembali ke posisi awal.

  if (servoIndex >= 1) {

    servos[servoIndex].write(SORT_REST_ANGLE);
  }

  delay(300);

  Serial.println(
    "Konveyor berhenti, sortir selesai"
  );
}

// ====================================
// SETUP
// ====================================

void setup() {

  Serial.begin(115200);

  // ========== INISIALISASI MOTOR MCPWM ==========

  pinMode(IN1, OUTPUT);

  pinMode(IN2, OUTPUT);

  pinMode(ENA, OUTPUT);

  digitalWrite(IN1, LOW);

  digitalWrite(IN2, LOW);

  digitalWrite(ENA, LOW);

  // MCPWM menggunakan periferal terpisah dari LEDC servo.

  esp_err_t motorPinResult = mcpwm_gpio_init(
    MCPWM_UNIT_0,
    MCPWM0A,
    ENA
  );

  mcpwm_config_t pwm_config = {};

  pwm_config.frequency = 1000;
  pwm_config.cmpr_a = 0;
  pwm_config.cmpr_b = 0;
  pwm_config.counter_mode = MCPWM_UP_COUNTER;
  pwm_config.duty_mode = MCPWM_DUTY_MODE_0;

  esp_err_t motorPwmResult = mcpwm_init(
    MCPWM_UNIT_0,
    MCPWM_TIMER_0,
    &pwm_config
  );

  if (
    motorPinResult != ESP_OK ||
    motorPwmResult != ESP_OK
  ) {

    digitalWrite(IN1, LOW);
    digitalWrite(IN2, LOW);

    Serial.println("ERROR: MCPWM motor gagal!");

    while (true) {
      delay(1000);
    }
  }

  motorStop();

  // ========== INISIALISASI LED RGB ==========

  pinMode(LED_R, OUTPUT);

  pinMode(LED_G, OUTPUT);

  pinMode(LED_B, OUTPUT);

  rgbOff();

  // ========== INISIALISASI LCD ==========

  Wire.begin(LCD_SDA, LCD_SCL);
  Wire.setClock(100000);
  delay(100);

  lcd.init();
  Wire.setClock(100000);
  lcd.backlight();
  lcd.clear();

  lcdShow(
    "POPTATO SYSTEM",
    "Memulai sistem"
  );

  // ========== INISIALISASI SERVO ==========

  for (int i = 0; i < 5; i++) {

    servos[i].setPeriodHertz(50);

    servos[i].attach(
      SERVO_PINS[i],
      500,
      2400
    );

    servos[i].write(
      i == 0 ? REST_ANGLE : SORT_REST_ANGLE
    );

    delay(300);
  }

  // ========== INISIALISASI HX711 ==========

  scale.begin(HX_DOUT, HX_SCK);

  if (!scale.wait_ready_timeout(3000)) {

    Serial.println(
      "HX711 TIDAK TERDETEKSI"
    );

    lcdShow(
      "ERROR HX711",
      "Periksa kabel"
    );

    while (true) {
      delay(1000);
    }
  }

  scale.set_scale(CALIBRATION_FACTOR);

  Serial.println(
    "Kosongkan timbangan selama 5 detik"
  );

  lcdShow(
    "KALIBRASI",
    "Kosongkan load"
  );

  delay(5000);

  scale.tare(30);

  // ========== KONEKSI WIFI ==========

  WiFi.mode(WIFI_STA);

  WiFi.begin(
    WIFI_SSID,
    WIFI_PASSWORD
  );

  lcdShow(
    "POPTATO SYSTEM",
    "Connecting WiFi"
  );

  Serial.println(
    "Menghubungkan Wi-Fi..."
  );

  unsigned long started = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - started < 12000
  ) {

    delay(300);
  }

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println(
      "Wi-Fi terhubung"
    );

    Serial.println(WiFi.localIP());

    lcdShow(
      "WiFi Connected",
      "Sistem siap"
    );

  } else {

    Serial.println("Wi-Fi offline");

    lcdShow(
      "WiFi Offline",
      "Reconnecting..."
    );
  }

  delay(1000);

  Serial.println(
    "POPTATO SIAP"
  );
}

// ====================================
// LOOP UTAMA
// ====================================

void loop() {

  // ========== CEK WIFI ==========

  if (WiFi.status() != WL_CONNECTED) {

    rgbOff();

    lcdShow(
      "WiFi OFFLINE",
      "Menghubungkan"
    );

    static unsigned long lastRetry = 0;

    if (millis() - lastRetry > 10000) {

      WiFi.reconnect();

      lastRetry = millis();
    }

    delay(200);

    return;
  }

  // ========== TUNGGU TIMBANGAN KOSONG ==========

  if (waitingForEmpty) {

    float remaining;

    if (
      readStableWeight(remaining) &&
      abs(remaining) < MIN_WEIGHT_G
    ) {

      waitingForEmpty = false;

      rgbOff();

      Serial.println(
        "Timbangan kosong"
      );

      lcdShow(
        "POPTATO READY",
        "Menunggu foto"
      );
    }

    delay(200);

    return;
  }

  // ========== INTERVAL POLLING ==========

  if (millis() - lastPollMs < POLL_MS) {
    return;
  }

  lastPollMs = millis();

  String commandId;
  String condition;

  // ========== MENUNGGU HASIL CNN ==========

  if (!fetchPending(commandId, condition)) {

    rgbOff();

    lcdShow(
      "POPTATO READY",
      "Menunggu foto"
    );

    return;
  }

  // ========== INDIKATOR HASIL CNN ==========

  if (condition == "GOOD") {

    rgbGood();

    Serial.println(
      "LED HIJAU - KENTANG GOOD"
    );

  } else {

    rgbBad();

    Serial.println(
      "LED MERAH - KENTANG BAD"
    );
  }

  lcdShow(
    "CNN: " + condition,
    "Tunggu berat"
  );

  // ========== MEMBACA BERAT ==========

  float weight = 0.0f;

  if (!readStableWeight(weight)) {

    Serial.println("Menunggu berat stabil...");

    return;
  }

  if (weight < MIN_WEIGHT_G) {

    Serial.printf(
      "Berat terlalu kecil: %.2f gram\n",
      weight
    );

    return;
  }

  Serial.printf(
    "BERAT VALID: %.2f gram\n",
    weight
  );

  // ========== KLAIM PERINTAH ==========

  String response;

  if (!httpPost(
        "/hardware/perintah/" + commandId + "/mulai",
        "{}",
        response
      )) {

    lcdShow(
      "ERROR PERINTAH",
      "Klaim gagal"
    );

    Serial.println(
      "Klaim gagal, mekanisme tidak dijalankan"
    );

    rgbOff();

    return;
  }

  lastExecutedId = commandId;

  // ========== KIRIM BERAT KE DASHBOARD ==========

  String weightJson =
    "{\"berat_gram\":" +
    String(weight, 2) +
    "}";

  if (!httpPost(
        "/hardware/berat",
        weightJson,
        response
      )) {

    Serial.println(
      "Monitoring berat gagal, sortir berlanjut"
    );
  }

  Serial.printf(
    "Perintah %s | %s | %.2f gram\n",
    commandId.c_str(),
    condition.c_str(),
    weight
  );

  // ========== TAMPILKAN BERAT DAN GRADE ==========

  lcdShow(
    condition + " " + String(weight, 1) + " g",
    condition == "GOOD"
      ? weightCategory(weight)
      : "REJECT"
  );

  // ========== JALANKAN SORTIR ==========

  sortPhysical(condition, weight);

  // Matikan LED setelah sortir fisik selesai

  rgbOff();

  // ========== KONFIRMASI SELESAI KE API ==========

  String finishedJson =
    "{\"id\":\"" +
    commandId +
    "\",\"berat_gram\":" +
    String(weight, 2) +
    "}";

  if (!httpPost(
        "/hardware/perintah/selesai",
        finishedJson,
        response
      )) {

    lcdShow(
      "SORTIR SELESAI",
      "API belum update"
    );

    Serial.println(
      "Gagal update selesai. Periksa API secara manual."
    );

  } else {

    lcdShow(
      "SORTIR SELESAI",
      "Data tersimpan"
    );

    Serial.println(
      "Database/command diperbarui: SELESAI"
    );
  }

  waitingForEmpty = true;

  delay(500);
}