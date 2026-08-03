/*
 * =====================================================================
 * ĐỒ ÁN: BẪY CÔN TRÙNG THÔNG MINH (ESP32 + MQTT + ThingsBoard)
 * =====================================================================
 * - Đọc nhiệt độ / độ ẩm (DHT22)
 * - Đếm côn trùng qua cảm biến hồng ngoại (mô phỏng bằng nút nhấn) với
 *   thuật toán chống dội (debounce)
 * - Gửi dữ liệu JSON lên MQTT Broker mỗi 5 phút, hoặc ngay khi số đếm
 *   thay đổi
 * - Lắng nghe lệnh điều khiển thủ công (bật/tắt đèn UV, quạt) từ Dashboard
 * =====================================================================
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <ArduinoJson.h>

// ---------------------- CẤU HÌNH WIFI (Wokwi) ----------------------
const char *WIFI_SSID = "Wokwi-GUEST";
const char *WIFI_PASSWORD = "";

// ---------------------- CẤU HÌNH MQTT ----------------------
// ĐÃ CHUYỂN SANG THINGSBOARD (dùng topic chuẩn - ổn định, không cần cấu hình
// Custom Transport). Nếu muốn quay lại test nhanh với HiveMQ, đổi 3 dòng dưới
// thành: MQTT_SERVER="broker.hivemq.com", MQTT_USER="", MQTT_PASS="".
const char *MQTT_SERVER = "thingsboard.cloud"; // hoặc demo.thingsboard.io
const int MQTT_PORT = 1883;
const char *MQTT_USER = "OQWM2hWjHzssQ4Dm3o1s"; // Access Token của thiết bị
const char *MQTT_PASS = "";

const char *MQTT_CLIENT_ID = "esp32-traptp01";
// Topic chuẩn của ThingsBoard (bắt buộc phải đúng tên này):
const char *TOPIC_TELEMETRY = "v1/devices/me/telemetry";
const char *TOPIC_CMD = "v1/devices/me/rpc/request/+";

// ---------------------- CHÂN KẾT NỐI ----------------------
// Tránh D1, D3 (TX/RX) và D15 (strapping pin) để không treo mạch
#define PIN_DHT 4
#define PIN_IR 5         // Nút nhấn giả lập cảm biến hồng ngoại
#define PIN_RELAY_UV 18  // Relay điều khiển đèn UV
#define PIN_RELAY_FAN 19 // Relay điều khiển quạt hút

#define DHTTYPE DHT22
DHT dht(PIN_DHT, DHTTYPE);

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ---------------------- BIẾN TRẠNG THÁI ----------------------
volatile int bugCount = 0;
volatile unsigned long lastInterruptTime = 0;
const unsigned long DEBOUNCE_DELAY_MS = 200; // chống dội theo yêu cầu đồ án

bool manualMode = false; // false = tự động, true = điều khiển tay từ Dashboard
bool fanState = false;
bool uvState = false;

unsigned long lastPublish = 0;
const unsigned long PUBLISH_INTERVAL_MS = 5UL * 60UL * 1000UL; // 5 phút
int lastPublishedCount = -1;

// DHT22 cần tối thiểu ~2 giây giữa 2 lần đọc, đọc nhanh hơn sẽ ra giá trị rác
const unsigned long DHT_READ_INTERVAL_MS = 2500;
unsigned long lastDhtRead = 0;
float lastTemperature = NAN;
float lastHumidity = NAN;

// ---------------------- HÀM NGẮT ĐẾM CÔN TRÙNG ----------------------
void IRAM_ATTR onBugDetected()
{
  // Kịch bản 3: Bỏ qua tín hiệu IR khi thiết bị đang tắt
  // (Đang ở chế độ manual và cả UV, Quạt đều OFF)
  if (manualMode && !uvState && !fanState)
  {
    return;
  }

  unsigned long now = millis();
  if (now - lastInterruptTime > DEBOUNCE_DELAY_MS)
  {
    // Kịch bản 3: Khống chế số lượng đếm tối đa là 1000
    if (bugCount < 100)
    {
      bugCount++;
      lastInterruptTime = now;

      // Kịch bản 2: In log ra Serial Monitor
      Serial.println("Insect detected!");
    }
  }
}

// ---------------------- KẾT NỐI WIFI ----------------------
void connectWiFi()
{
  Serial.print("Đang kết nối WiFi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(300);
    Serial.print(".");
  }
  Serial.println("\nWiFi đã kết nối. IP: " + WiFi.localIP().toString());
}

// ---------------------- CẬP NHẬT RELAY ----------------------
void applyRelayStates()
{
  digitalWrite(PIN_RELAY_UV, uvState ? HIGH : LOW);
  digitalWrite(PIN_RELAY_FAN, fanState ? HIGH : LOW);
}

// ---------------------- XỬ LÝ LỆNH TỪ DASHBOARD (Subscribe) ----------------------
// ThingsBoard gửi RPC dạng: {"method":"setFan","params":true}
// tới topic: v1/devices/me/rpc/request/{requestId}
void mqttCallback(char *topic, byte *payload, unsigned int length)
{
  String topicStr = String(topic);
  String msg;
  for (unsigned int i = 0; i < length; i++)
    msg += (char)payload[i];
  Serial.println("Nhận lệnh [" + topicStr + "]: " + msg);

  StaticJsonDocument<200> doc;
  DeserializationError err = deserializeJson(doc, msg);
  if (err)
  {
    Serial.println("Lỗi phân tích JSON lệnh: " + String(err.c_str()));
    return;
  }

  String method = doc["method"] | "";

  if (method == "setFan")
  {
    fanState = doc["params"].as<bool>();
    manualMode = true; // có lệnh tay -> chuyển sang chế độ thủ công
  }
  else if (method == "setUv")
  {
    uvState = doc["params"].as<bool>();
    manualMode = true;
  }
  else if (method == "setMode")
  {
    // params gửi lên là chuỗi "manual" hoặc "auto"
    manualMode = String((const char *)doc["params"]) == "manual";
  }

  applyRelayStates();

  // Trả lời RPC để widget trên Dashboard không bị treo chờ phản hồi
  int lastSlash = topicStr.lastIndexOf('/');
  String requestId = topicStr.substring(lastSlash + 1);
  String responseTopic = "v1/devices/me/rpc/response/" + requestId;
  mqttClient.publish(responseTopic.c_str(), "{}");
}

// ---------------------- KẾT NỐI MQTT ----------------------
void connectMQTT()
{
  while (!mqttClient.connected())
  {
    Serial.print("Đang kết nối MQTT...");
    if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS))
    {
      Serial.println(" thành công!");
      mqttClient.subscribe(TOPIC_CMD);
    }
    else
    {
      Serial.print(" thất bại, mã lỗi=");
      Serial.print(mqttClient.state());
      Serial.println(" -> thử lại sau 3 giây");
      delay(3000);
    }
  }
}

// ---------------------- GỬI DỮ LIỆU LÊN MQTT (Publish) ----------------------
void publishTelemetry(float temperature, float humidity)
{
  StaticJsonDocument<200> doc;
  doc["temperature"] = temperature;
  doc["humidity"] = humidity;
  doc["bug_count"] = bugCount;

  // Kịch bản 3: Đẩy trạng thái cảnh báo lên ThingsBoard khi hộp đầy
  if (bugCount >= 100)
  {
    doc["alarm"] = "CẢNH BÁO: Hộp chứa đã đầy!";
  }
  else
  {
    doc["alarm"] = ""; // Xóa cảnh báo nếu chưa đầy
  }

  char buffer[200];
  serializeJson(doc, buffer);

  // Lưu ý: thư viện PubSubClient chỉ hỗ trợ QoS 0 khi publish.
  mqttClient.publish(TOPIC_TELEMETRY, buffer, false);
  Serial.println("Đã gửi: " + String(buffer));

  lastPublish = millis();
  lastPublishedCount = bugCount;
}

// ---------------------- SETUP ----------------------
void setup()
{
  Serial.begin(115200);
  dht.begin();

  pinMode(PIN_IR, INPUT_PULLDOWN);
  pinMode(PIN_RELAY_UV, OUTPUT);
  pinMode(PIN_RELAY_FAN, OUTPUT);
  applyRelayStates();

  attachInterrupt(digitalPinToInterrupt(PIN_IR), onBugDetected, RISING);

  connectWiFi();
  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
}

// ---------------------- LOOP ----------------------
void loop()
{
  if (WiFi.status() != WL_CONNECTED)
    connectWiFi();
  if (!mqttClient.connected())
    connectMQTT();
  mqttClient.loop();

  // Chỉ đọc DHT22 theo chu kỳ tối thiểu, không đọc mỗi vòng loop()
  if (millis() - lastDhtRead >= DHT_READ_INTERVAL_MS)
  {
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    if (isnan(h) || isnan(t))
    {
      Serial.println("Lỗi đọc cảm biến DHT22! Giữ nguyên giá trị hợp lệ gần nhất.");
    }
    else
    {
      lastHumidity = h;
      lastTemperature = t;
    }
    lastDhtRead = millis();
  }

  bool timeToPublish = millis() - lastPublish >= PUBLISH_INTERVAL_MS;
  bool countChanged = bugCount != lastPublishedCount;
  bool hasValidReading = !isnan(lastTemperature) && !isnan(lastHumidity);

  if (hasValidReading && (timeToPublish || countChanged))
  {
    publishTelemetry(lastTemperature, lastHumidity);
  }

  // Chế độ tự động (khi Dashboard chưa gửi lệnh thủ công)
  if (!manualMode)
  {
    uvState = true;              // đèn UV luôn bật để dẫn dụ côn trùng
    fanState = (bugCount >= 10); // bật quạt hút khi côn trùng đạt ngưỡng
    applyRelayStates();
  }

  delay(200);
}
