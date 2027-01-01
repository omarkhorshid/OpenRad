#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <SPIFFS.h>
#include "connectivity.h"
#include "settings.h"
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include "geiger.h"
#include <string.h>
#include "time.h"
#include "hardware.h"

int mqtt_publish_interval = 500; //MQTT Publish Interval

AsyncWebServer server(80);

AsyncWebSocket ws("/ws");

// PubSubClient busy-waits on Client::available() while waiting for broker
// replies (up to its socket timeout) without ever blocking. That keeps the
// CPU0 idle task from running and the task watchdog resets the device.
// This wrapper delegates to the real transport but sleeps for one tick
// whenever no data is available, turning those spins into blocking waits.
class YieldingClient : public Client
{
public:
    void setTransport(Client &c) { inner = &c; }

    int connect(IPAddress ip, uint16_t port) override { return inner->connect(ip, port); }
    int connect(const char *host, uint16_t port) override { return inner->connect(host, port); }
    size_t write(uint8_t b) override { return inner->write(b); }
    size_t write(const uint8_t *buf, size_t size) override { return inner->write(buf, size); }
    int available() override
    {
        int n = inner->available();
        if (n <= 0)
        {
            vTaskDelay(1);
        }
        return n;
    }
    int read() override { return inner->read(); }
    int read(uint8_t *buf, size_t size) override { return inner->read(buf, size); }
    int peek() override { return inner->peek(); }
    void flush() override { inner->flush(); }
    void stop() override { inner->stop(); }
    uint8_t connected() override { return inner->connected(); }
    operator bool() override { return inner->connected(); }

private:
    Client *inner = nullptr;
};

// WiFiClientSecure::setInsecure() sets a protected flag that nothing in this
// core version (2.0.x) clears again, and it takes precedence over setCACert().
// This subclass can switch cleanly between the two modes.
class MqttTlsClient : public WiFiClientSecure
{
public:
    // ca_pem must stay valid while connected (it points into settings)
    void useCACert(const char *ca_pem)
    {
        setInsecure(); // reset cert/key/psk pointers
        _use_insecure = false;
        setCACert(ca_pem);
    }
    void useInsecure() { setInsecure(); }
};

WiFiClient plainClient;
MqttTlsClient tlsClient;
YieldingClient mqttTransport;
PubSubClient client(mqttTransport);

#define MQTT_TLS_HANDSHAKE_TIMEOUT_S 10
#define MQTT_RECONNECT_INTERVAL_MS 5000
#define MQTT_SOCKET_TIMEOUT_S 5
// Certificate validity dates can't be checked until NTP has set the clock
#define MQTT_MIN_VALID_EPOCH 1700000000 // 2023-11-14
// Largest accepted POST /settings/mqtt body (CA cert + other fields)
#define MQTT_SETTINGS_MAX_BODY (MQTT_CA_CERT_MAX_LEN + 2048)

// Thread-safety model for the MQTT client:
// - mqtt_client_mutex guards `client` (and the transports) plus the MQTT
//   settings strings it points into (PubSubClient keeps a raw pointer to the
//   host string). Only mqtt_task takes it in normal operation, and it may hold
//   it for a whole TLS handshake.
// - Other tasks (AsyncTCP web handlers, the LVGL GUI) never touch the client.
//   They post requests (disconnect / new settings) that mqtt_task applies
//   under the client mutex, so they never block on a slow connect.
// - mqtt_request_mutex guards the pending-request slot and readers of the MQTT
//   settings from other tasks; it is only ever held briefly.
static SemaphoreHandle_t mqtt_client_mutex = NULL;
static SemaphoreHandle_t mqtt_request_mutex = NULL;

struct MqttPendingSettings
{
    String host;
    int port;
    bool tls;
    String username;
    String password;
    String client_id;
    String doserate_topic;
    String dose_topic;
    String ca_cert;
};
static MqttPendingSettings mqtt_pending_settings;
static bool mqtt_settings_pending = false;      // guarded by mqtt_request_mutex
static volatile bool mqtt_disconnect_pending = false;
static volatile int mqtt_cached_state = MQTT_DISCONNECTED;

static bool mqtt_verify_server_cert()
{
    return get_mqtt_tls() && (get_mqtt_ca_cert()[0] != '\0');
}

// Select plain TCP or TLS transport and apply broker host/port from settings.
// TLS verifies the broker's certificate against the stored CA certificate
// (including the host name); with no CA certificate stored it encrypts
// without verifying.
// Caller must hold mqtt_client_mutex (or be in init before mqtt_task runs).
static void mqtt_configure()
{
    if (get_mqtt_tls())
    {
        if (mqtt_verify_server_cert())
        {
            tlsClient.useCACert(get_mqtt_ca_cert());
        }
        else
        {
            tlsClient.useInsecure();
        }
        tlsClient.setHandshakeTimeout(MQTT_TLS_HANDSHAKE_TIMEOUT_S);
        mqttTransport.setTransport(tlsClient);
    }
    else
    {
        mqttTransport.setTransport(plainClient);
    }
    client.setServer(get_mqtt_host(), get_mqtt_port());
    // Give up on an unresponsive broker after 5 s instead of the default 15 s
    client.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);
}

JsonDocument deserializeData(AsyncWebServerRequest *request, uint8_t *data)
{
    JsonDocument doc;
    doc.clear();
    DeserializationError error = deserializeJson(doc, (const char *)data, request->contentLength());
    if (error)
    {
        request->send(400, "application/json", "{\"error\":\"Couldn't Parse the request content.\"}");
        doc.clear();
    }
    return doc;
}

void wifi_settings_request_handler(AsyncWebServerRequest *request, uint8_t *data)
{
    JsonDocument obj = deserializeData(request, data);
    const char *ssid = obj["ssid"];
    const char *pass = obj["password"];
    set_wifi_sta_ssid((char *)ssid);
    set_wifi_sta_pass((char *)pass);
}

// Caller must hold mqtt_client_mutex.
static void mqtt_connect(const char *mqtt_client_id, const char *mqtt_username, const char *mqtt_password)
{
    if (!client.connected())
    {
        if (client.connect(mqtt_client_id, mqtt_username, mqtt_password))
        {
            Serial.println("MQTT connected");
            return;
        }
        // PubSubClient state: -4 timeout, -2 TCP/TLS connect failed,
        // 1..5 broker rejected the CONNECT (see MQTT_CONNECT_* in connectivity.h)
        Serial.printf("MQTT connect failed, state %d\n", client.state());
        if (get_mqtt_tls())
        {
            // lastError() holds the last start_ssl_client() result: a negative
            // mbedTLS/socket error, or the (positive) socket fd if TLS succeeded
            char err[96];
            int tls_result = tlsClient.lastError(err, sizeof(err));
            if (tls_result < 0)
            {
                Serial.printf("MQTT TLS error %d: %s\n", tls_result, err);
            }
            else
            {
                Serial.println("MQTT TLS handshake OK, failure was at MQTT level");
            }
        }
    }
}

// Safe to call from any task (e.g. the GUI): the disconnect is carried out by
// mqtt_task on its next iteration.
void mqtt_disconnect()
{
    mqtt_disconnect_pending = true;
}

// Safe to call from any task: returns the last state seen by mqtt_task.
int mqtt_state()
{
    return mqtt_cached_state;
}

// Apply any requests posted by other tasks. Caller must hold mqtt_client_mutex.
static void mqtt_process_requests()
{
    bool reconfigure = false;
    if (xSemaphoreTake(mqtt_request_mutex, portMAX_DELAY) == pdTRUE)
    {
        if (mqtt_settings_pending)
        {
            // Disconnect before replacing the settings strings: the client and
            // the TLS transport hold raw pointers into them (host, CA cert).
            client.disconnect();
            mqtt_disconnect_pending = false;
            set_mqtt_ca_cert(mqtt_pending_settings.ca_cert.c_str());
            set_mqtt_host((char *)mqtt_pending_settings.host.c_str());
            set_mqtt_port(mqtt_pending_settings.port);
            set_mqtt_tls(mqtt_pending_settings.tls);
            set_mqtt_username((char *)mqtt_pending_settings.username.c_str());
            set_mqtt_password((char *)mqtt_pending_settings.password.c_str());
            set_mqtt_client_id((char *)mqtt_pending_settings.client_id.c_str());
            set_mqtt_doserate_topic((char *)mqtt_pending_settings.doserate_topic.c_str());
            set_mqtt_dose_topic((char *)mqtt_pending_settings.dose_topic.c_str());
            mqtt_settings_pending = false;
            reconfigure = true;
        }
        xSemaphoreGive(mqtt_request_mutex);
    }

    if (mqtt_disconnect_pending)
    {
        mqtt_disconnect_pending = false;
        client.disconnect();
    }
    if (reconfigure)
    {
        mqtt_configure();
    }
}

// data must hold the complete request body (len bytes). Sends the response.
void mqtt_settings_request_handler(AsyncWebServerRequest *request, const char *data, size_t len)
{
    JsonDocument obj;
    if (deserializeJson(obj, data, len))
    {
        request->send(400, "application/json", "{\"message\":\"Couldn't parse the request content.\"}");
        return;
    }
    String ca_cert = obj["caCert"] | "";
    ca_cert.trim();
    if (ca_cert.length() > MQTT_CA_CERT_MAX_LEN)
    {
        request->send(400, "application/json", "{\"message\":\"CA certificate is too large (max 4096 bytes).\"}");
        return;
    }
    if (ca_cert.length() && ca_cert.indexOf("-----BEGIN CERTIFICATE-----") < 0)
    {
        request->send(400, "application/json", "{\"message\":\"CA certificate must be in PEM format (-----BEGIN CERTIFICATE-----).\"}");
        return;
    }
    if (xSemaphoreTake(mqtt_request_mutex, portMAX_DELAY) == pdTRUE)
    {
        mqtt_pending_settings.ca_cert = ca_cert;
        mqtt_pending_settings.host = obj["broker"] | "";
        mqtt_pending_settings.port = atoi(obj["port"] | "1883");
        mqtt_pending_settings.tls = obj["tls"] | false;
        mqtt_pending_settings.username = obj["username"] | "";
        // The web UI never receives the stored password, so an empty or missing
        // password means "keep the current one" (or one saved but not yet applied).
        const char *password = obj["password"] | "";
        if (password[0] != '\0')
        {
            mqtt_pending_settings.password = password;
        }
        else if (!mqtt_settings_pending)
        {
            mqtt_pending_settings.password = get_mqtt_password();
        }
        mqtt_pending_settings.client_id = obj["clientId"] | "";
        mqtt_pending_settings.doserate_topic = obj["doseTopic"] | "";
        mqtt_pending_settings.dose_topic = obj["totalDoseTopic"] | "";
        mqtt_settings_pending = true;
        xSemaphoreGive(mqtt_request_mutex);
    }
    request->send(200, "application/json", "{\"message\":\"OK\"}");
}

void set_settings_request_handler(AsyncWebServerRequest *request, uint8_t *data)
{
    JsonDocument obj = deserializeData(request, data);
    bool clicker_en = obj["generalSettings"]["clicker"];
    bool alarm_en = obj["generalSettings"]["alarm"];
    double alarm_thr = obj["generalSettings"]["alarmThr"];
    int screen_brightness = obj["displaySettings"]["brightness"];
    int window_size = obj["measurementSettings"]["windowSize"];
    int sample_period = obj["measurementSettings"]["samplingPeriod"];
    set_clicker_enabled(clicker_en);
    set_alarm_enabled(alarm_en);
    set_alarm_threshold(alarm_thr);
    set_screen_brightness(screen_brightness);
    set_measurement_window_size(window_size);
    set_measurement_update_period(sample_period);
    apply_screen_brightness(screen_brightness);
}

void onEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len)
{
    switch (type)
    {
    case WS_EVT_CONNECT:
        Serial.printf("WebSocket client #%u connected from %s\n", client->id(), client->remoteIP().toString().c_str());
        break;
    case WS_EVT_DISCONNECT:
        Serial.printf("WebSocket client #%u disconnected\n", client->id());
        break;
    case WS_EVT_DATA:
        //   handleWebSocketMessage(arg, data, len);
        break;
    case WS_EVT_PONG:
    case WS_EVT_ERROR:
        break;
    }
}

void websocket_init()
{
    ws.onEvent(onEvent);
    server.addHandler(&ws);
}

void list_available_networks_handler(AsyncWebServerRequest *request)
{
    JsonDocument doc;
    // Create JSON document
    doc.clear();
    JsonArray networks = doc["networks"].to<JsonArray>();

    int numNetworks = WiFi.scanComplete();
    if (numNetworks == -1)
    {
        Serial.println("Scanning failed!");
        request->send(500, "text/plain", "Scanning failed!");
        return;
    }

    // Loop through scanned networks and add them to the JSON array
    for (int i = 0; i < numNetworks; i++)
    {
        JsonObject network = networks.add<JsonObject>();
        network["ssid"] = WiFi.SSID(i);
        network["bssid"] = WiFi.BSSIDstr(i);
        // network["channel"] = WiFi.channel(i);
        network["rssi"] = WiFi.RSSI(i);
        // network["encryption"] = WiFi.encryptionType(i);
    }
    char data[4096];
    // Send JSON response
    serializeJson(doc, data);
    request->send(200, "application/json", data);
    WiFi.scanNetworks(true);
}

int mqtt_connection_check_millis = 0;
void mqtt_loop()
{
    if (xSemaphoreTake(mqtt_client_mutex, portMAX_DELAY) != pdTRUE)
    {
        return;
    }

    // Handle requests even when MQTT/WiFi is disabled, so a disconnect
    // requested while disabling MQTT is still carried out.
    mqtt_process_requests();

    // Only talk to the broker once the station is associated and has an IP.
    // Calling into lwip/DNS (client.connect -> hostByName) while WiFi is still
    // starting, in AP mode or after WiFi was turned off can crash the ESP32.
    if (get_wifi_enabled() && get_mqtt_enabled() && (WiFi.status() == WL_CONNECTED))
    {
        if (!client.connected())
        {
            // Back off between connection attempts: each attempt blocks this
            // task (DNS + TCP/TLS handshake), no point retrying every 500 ms
            // With certificate verification the clock must be set (NTP) first,
            // otherwise mbedTLS rejects the certificate as not yet valid
            bool clock_ok = !mqtt_verify_server_cert() || (time(nullptr) > MQTT_MIN_VALID_EPOCH);
            if (clock_ok && (millis() - mqtt_connection_check_millis) > MQTT_RECONNECT_INTERVAL_MS)
            {
                mqtt_connect(get_mqtt_client_id(), get_mqtt_username(), get_mqtt_password());
                mqtt_connection_check_millis = millis();
            }
        }
        else if ((millis() - mqtt_connection_check_millis) > mqtt_publish_interval)
        {
            String dr_payload = String(get_usv(), 4);
            client.publish(get_mqtt_doserate_topic(), dr_payload.c_str());
            String d_payload = String(get_dose(), 4);
            client.publish(get_mqtt_dose_topic(), d_payload.c_str());
            mqtt_connection_check_millis = millis();
        }
        client.loop();
    }

    mqtt_cached_state = client.state();
    xSemaphoreGive(mqtt_client_mutex);
}

JsonDocument doc;
int ws_connection_check_millis = 0;
void ws_loop()
{
    if (get_wifi_enabled() && (ws.getClients().length()))
    {
        if ((millis() - ws_connection_check_millis) > 500)
        {
            struct tm timeInfo;
            getLocalTime(&timeInfo, 100);
            char formattedTime[24];
            strftime(formattedTime, sizeof(formattedTime), "%Y-%m-%d %H:%M:%S", &timeInfo);
            doc["time"] = formattedTime;
            doc["uSv"] = get_usv();
            doc["total_uSv"] = get_dose();
            doc["CPM"] = get_cpm();
            doc["danger_threshold"] = get_alarm_threshold();
            doc["mqtt_status"] = mqtt_state();
            String jsonString;
            serializeJson(doc, jsonString);
            ws.textAll(jsonString);
            ws_connection_check_millis = millis();
            ws.cleanupClients();
        }
    }
}

void mqtt_task(void *pvParameters)
{
    while (1)
    {
        mqtt_loop();
        delay(1);
    }
}

void ws_task(void *pvParameters)
{
    while (1)
    {
        ws_loop();
        delay(1);
    }
}

void get_wifi_data_handler(AsyncWebServerRequest *request)
{
    JsonDocument data;
    data["ssid"] = get_wifi_sta_ssid();
    data["password"] = "**************";
    String jsonstr;
    serializeJson(data, jsonstr);
    request->send(200, "application/json", jsonstr);
}

void get_mqtt_data_handler(AsyncWebServerRequest *request)
{
    JsonDocument data;
    String jsonstr;
    // MQTT settings strings are only modified by mqtt_task while holding
    // mqtt_request_mutex, so reading them under it is safe.
    if (xSemaphoreTake(mqtt_request_mutex, portMAX_DELAY) == pdTRUE)
    {
        if (mqtt_settings_pending)
        {
            // Saved but not yet applied by mqtt_task: report what was saved
            data["broker"] = mqtt_pending_settings.host;
            data["port"] = mqtt_pending_settings.port;
            data["tls"] = mqtt_pending_settings.tls;
            data["username"] = mqtt_pending_settings.username;
            data["passwordSet"] = mqtt_pending_settings.password.length() > 0;
            data["clientId"] = mqtt_pending_settings.client_id;
            data["doseTopic"] = mqtt_pending_settings.doserate_topic;
            data["totalDoseTopic"] = mqtt_pending_settings.dose_topic;
            data["caCert"] = mqtt_pending_settings.ca_cert;
        }
        else
        {
            data["broker"] = get_mqtt_host();
            data["port"] = get_mqtt_port();
            data["tls"] = get_mqtt_tls();
            data["username"] = get_mqtt_username();
            data["passwordSet"] = get_mqtt_password()[0] != '\0';
            data["clientId"] = get_mqtt_client_id();
            data["doseTopic"] = get_mqtt_doserate_topic();
            data["totalDoseTopic"] = get_mqtt_dose_topic();
            data["caCert"] = get_mqtt_ca_cert();
        }
        serializeJson(data, jsonstr);
        xSemaphoreGive(mqtt_request_mutex);
    }
    request->send(200, "application/json", jsonstr);
}

void get_settings_data_handler(AsyncWebServerRequest *request)
{
    JsonDocument data;
    data["generalSettings"].to<JsonObject>();
    data["generalSettings"]["clicker"] = get_clicker_enabled();
    data["generalSettings"]["alarm"] = get_alarm_enabled();
    data["generalSettings"]["alarmThr"] = get_alarm_threshold();
    data["displaySettings"].to<JsonObject>();
    data["displaySettings"]["brightness"] = get_screen_brightness();
    data["measurementSettings"].to<JsonObject>();
    data["measurementSettings"]["windowSize"] = get_measurement_window_size();
    data["measurementSettings"]["samplingPeriod"] = get_measurement_update_period();
    String jsonstr;
    serializeJson(data, jsonstr);
    request->send(200, "application/json", jsonstr);
}

void connectivity_init()
{
    mqtt_client_mutex = xSemaphoreCreateMutex();
    mqtt_request_mutex = xSemaphoreCreateMutex();
    if (mqtt_client_mutex == NULL || mqtt_request_mutex == NULL)
    {
        Serial.println("Failed to create MQTT mutexes");
        return;
    }

    if (!SPIFFS.begin(true))
    {
        Serial.println("An Error has occurred while mounting SPIFFS");
        return;
    }
    //   while (WiFi.status() != WL_CONNECTED) {
    //     delay(1000);
    //     Serial.println("Connecting to WiFi...");
    //   }
    //   Serial.println("Connected to WiFi");

    //   // Print the ESP32's IP address
    //   Serial.print("ESP32 Web Server's IP address: ");
    //   Serial.println(WiFi.localIP());
    // Define a route to serve the HTML page
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(SPIFFS, "/index.html", String(), false); });

    server.on("/eye_closed.svg", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(SPIFFS, "/eye_closed.svg", String(), false); });
    server.on("/eye_open.svg", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(SPIFFS, "/eye_open.svg", String(), false); });
    server.on("/refresh.svg", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(SPIFFS, "/refresh.svg", String(), false); });
    server.on("/chart.js", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(SPIFFS, "/chart.js", String(), false); });

    server.on("/settings/wifi", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
              {
        wifi_settings_request_handler(request, data);
        request->send(200, "application/json", "{\"message\":\"OK\"}");
        delay(1000);
        enable_wifi_sta(); });

    server.on("/settings/wifi", HTTP_GET, [](AsyncWebServerRequest *request)
              { get_wifi_data_handler(request); });

    // The body can arrive in several chunks (a CA certificate makes it larger
    // than one TCP segment), so collect it before parsing. request->_tempObject
    // is freed by the server when the request is destroyed.
    server.on("/settings/mqtt", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
              {
        if (total > MQTT_SETTINGS_MAX_BODY)
        {
            if (index == 0)
                request->send(413, "application/json", "{\"message\":\"Request too large.\"}");
            return;
        }
        if (index == 0)
        {
            request->_tempObject = malloc(total + 1);
        }
        char *body = (char *)request->_tempObject;
        if (body == NULL)
        {
            if (index == 0)
                request->send(500, "application/json", "{\"message\":\"Out of memory.\"}");
            return;
        }
        memcpy(body + index, data, len);
        if (index + len == total)
        {
            body[total] = '\0';
            mqtt_settings_request_handler(request, body, total);
        } });

    server.on("/settings/mqtt", HTTP_GET, [](AsyncWebServerRequest *request)
              { get_mqtt_data_handler(request); });

    server.on("/settings", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
              {
        set_settings_request_handler(request, data);
        request->send(200, "application/json", "{\"message\":\"OK\"}"); });

    server.on("/settings", HTTP_GET, [](AsyncWebServerRequest *request)
              { get_settings_data_handler(request); });

    server.on("/list-available-networks", HTTP_GET, [](AsyncWebServerRequest *request)
              { list_available_networks_handler(request); });

    if (get_wifi_enabled())
    {
        enable_wifi();
    }

    // Configure regardless of the enabled flag, so enabling MQTT later from
    // the GUI connects to the stored broker. mqtt_task isn't running yet, so
    // no lock is needed here.
    mqtt_configure();
    // TLS handshake (mbedTLS) needs considerably more stack than plain TCP.
    // (PubSubClient's busy-waits are made to block by YieldingClient, so this
    // task doesn't starve the CPU0 idle task / trip the task watchdog.)
    xTaskCreatePinnedToCore(mqtt_task, "mqtt_task", 8192, NULL, 1, NULL, 0);
    xTaskCreatePinnedToCore(ws_task, "ws_task", 4096, NULL, 1, NULL, 0);
    websocket_init();
}

char *get_ssid_name()
{
    char *ssid = (char *)malloc(33 * sizeof(char));
    if (WiFi.isConnected())
    {
        strcpy(ssid, WiFi.SSID().c_str());
        return ssid;
    }
    else
    {
        strcpy(ssid, "Not Connected");
        return ssid;
    }
}

long get_rssi_value()
{
    return WiFi.RSSI();
}

char *get_local_ip_addr()
{
    char *ipaddr = (char *)malloc(16 * sizeof(char));
    if (WiFi.isConnected())
    {
        strcpy(ipaddr, WiFi.localIP().toString().c_str());
        return ipaddr;
    }
    else
    {
        strcpy(ipaddr, "N/A");
        return ipaddr;
    }
}

void disable_wifi()
{
    server.end();
    WiFi.disconnect();
    WiFi.mode(WIFI_OFF);
}

void enable_wifi_sta()
{
    if (get_wifi_ap_enabled())
    {
        set_wifi_ap_enabled(0);
    }
    WiFi.mode(WIFI_STA);
    WiFi.begin(get_wifi_sta_ssid(), get_wifi_sta_pass());
}

void enable_wifi_ap()
{
    if (!get_wifi_ap_enabled())
    {
        set_wifi_ap_enabled(1);
    }
    WiFi.mode(WIFI_AP);
    WiFi.softAP(DEFAULT_WIFI_AP_SSID, DEFAULT_WIFI_AP_PASS);
}

void enable_wifi()
{
    if (get_wifi_ap_enabled())
    {
        enable_wifi_ap();
    }
    else
    {
        enable_wifi_sta();
    }
    server.begin();
}