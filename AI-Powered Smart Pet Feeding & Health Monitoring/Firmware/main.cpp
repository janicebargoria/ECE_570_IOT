#include <Arduino.h>
#include "secrets.h"  // Local credentials;
#include <HX711.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <stddef.h>

extern "C" {
    #include <user_interface.h>
}

// ==========================================
// WIFI AND SERVER CONFIGURATION
// ==========================================

// Your Wi-Fi credentials and device API key are in include/secrets.h.
const char* ssid = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// Your Hostinger domain; deploy the matching PHP receiver here.
const char* serverURL =
    "https://jbargoria.com/pet_insert.php";

const char* apiKey = FEEDING_API_KEY;

// ==========================================
// GPIO CONFIGURATION
// ==========================================

#define HX711_DOUT     D2
#define HX711_SCK      D1

#define TRIG_PIN       D7
#define ECHO_PIN       D6

#define OLED_SDA       D5
#define OLED_SCL       D4

#define REFILL_BUTTON  D3
#define RED_LED        D8

// ==========================================
// SYSTEM PARAMETERS
// ==========================================

#define CALIBRATION_FACTOR  22.14f

#define EMPTY_WEIGHT        10.0f
#define FULL_THRESHOLD      15.0f

#define MIN_CONSUMPTION     5.0f
#define STABLE_RANGE        5.0f

#define FILTER_ALPHA        0.25f
#define MEDIAN_SAMPLES      5
#define WEIGHT_SAMPLES      8

#define DETECTION_DISTANCE  20.0f
#define RELEASE_DISTANCE    25.0f

#define SESSION_TIMEOUT     3000UL
#define SETTLE_TIMEOUT      10000UL
#define DEBOUNCE_TIME       50UL
#define WARNING_DELAY       500UL

#define WIFI_RETRY_TIME     15000UL
#define HTTP_RETRY_TIME     5000UL

#define QUEUE_SIZE          16

// ==========================================
// OBJECTS
// ==========================================

HX711 scale;

Adafruit_SSD1306 display(128, 64, &Wire, -1);

// ==========================================
// WEIGHT VARIABLES
// ==========================================

long rawValue = 0;

float weight = 0;
float stableWeight = 0;

float medianSamples[MEDIAN_SAMPLES];
float samples[WEIGHT_SAMPLES];

int medianIndex = 0;
int medianCount = 0;

int sampleIndex = 0;
int sampleCount = 0;

bool weightInitialized = false;
bool weightStable = false;

unsigned long lastWeightTime = 0;

float baselineWeight = 0;
bool baselineValid = false;
unsigned long baselineTime = 0;

// ==========================================
// PRESENCE VARIABLES
// ==========================================

float distance = -1;

bool presence = false;
bool presenceCandidate = false;

unsigned long presenceChangeTime = 0;
unsigned long lastDistanceTime = 0;

// ==========================================
// SESSION VARIABLES
// ==========================================

enum SessionState
{
    IDLE,
    ACTIVE,
    WAIT_STABLE,
    BLOCKED
};

SessionState sessionState = BLOCKED;

float startWeight = 0;

unsigned long sessionStart = 0;
unsigned long lastPresence = 0;
unsigned long settleStart = 0;

// ==========================================
// BUTTON VARIABLES
// ==========================================

bool lastButtonReading = HIGH;
bool buttonState = HIGH;
bool refillPending = false;

unsigned long lastDebounceTime = 0;
unsigned long refillStart = 0;

// ==========================================
// DISPLAY VARIABLES
// ==========================================

const char* lastEvent = "READY";

float lastEventWeight = 0;
bool showEventWeight = false;

bool emptyBowl = false;
bool emptyCandidate = false;

unsigned long warningChangeTime = 0;
unsigned long eventTime = 0;
unsigned long lastDisplayTime = 0;
unsigned long lastSerialTime = 0;

// ==========================================
// WIFI VARIABLES
// ==========================================

unsigned long lastWifiAttempt = 0;
unsigned long lastHttpAttempt = 0;

bool previousWifiState = false;

// ==========================================
// EVENT TRANSMISSION QUEUE
// ==========================================

struct FeedingEvent
{
    int duration;
    float ate;
    int code;
    char requestId[48];
};

FeedingEvent eventQueue[QUEUE_SIZE];

int queueHead = 0;
int queueTail = 0;
int queueCount = 0;

uint32_t bootId1 = 0;
uint32_t bootId2 = 0;
uint32_t eventCounter = 0;

// Persistent tare and pending events; preserve request IDs on retry.
constexpr uint32_t STORAGE_MAGIC = 0x50455437UL;
struct SavedState
{
    uint32_t magic;
    long tareOffset;
    int count;
    FeedingEvent events[QUEUE_SIZE];
    uint32_t checksum;
};

uint32_t state_checksum(const SavedState &state)
{
    const uint8_t *bytes = reinterpret_cast<const uint8_t*>(&state);
    uint32_t hash = 2166136261UL;
    for (size_t i = 0; i < offsetof(SavedState, checksum); i++)
        hash = (hash ^ bytes[i]) * 16777619UL;
    return hash;
}

bool save_state()
{
    SavedState state = {};
    state.magic = STORAGE_MAGIC;
    state.tareOffset = scale.get_offset();
    state.count = queueCount;
    for (int i = 0; i < queueCount; i++)
        state.events[i] = eventQueue[(queueHead + i) % QUEUE_SIZE];
    state.checksum = state_checksum(state);
    EEPROM.put(0, state);
    if (!EEPROM.commit())
    {
        Serial.println("WARNING: Flash save failed");
        return false;
    }
    return true;
}

bool restore_state()
{
    SavedState state;
    EEPROM.get(0, state);
    if (state.magic != STORAGE_MAGIC || state.count < 0 ||
        state.count > QUEUE_SIZE || state.checksum != state_checksum(state))
        return false;
    scale.set_offset(state.tareOffset);
    queueHead = 0;
    queueCount = state.count;
    queueTail = queueCount % QUEUE_SIZE;
    for (int i = 0; i < queueCount; i++)
        eventQueue[i] = state.events[i];
    return true;
}

// ==========================================
// WIFI CONNECTION
// ==========================================

void check_wifi()
{
    bool connected =
        WiFi.status() == WL_CONNECTED;

    if (connected != previousWifiState)
    {
        previousWifiState = connected;

        if (connected)
        {
            Serial.println("WiFi connected");

            Serial.print("IP address: ");
            Serial.println(WiFi.localIP());
        }
        else
        {
            Serial.println("WiFi disconnected");
        }
    }

    if (!connected &&
        millis() - lastWifiAttempt >= WIFI_RETRY_TIME)
    {
        lastWifiAttempt = millis();

        Serial.println("Reconnecting WiFi...");

        WiFi.reconnect();
    }
}

// ==========================================
// GENERATE UNIQUE EVENT ID
// ==========================================

void generate_request_id(char* buffer, size_t length)
{
    eventCounter++;

    snprintf(
        buffer,
        length,
        "%06lx-%08lx-%08lx-%08lx",
        (unsigned long)ESP.getChipId(),
        (unsigned long)bootId1,
        (unsigned long)bootId2,
        (unsigned long)eventCounter
    );
}

// ==========================================
// QUEUE EVENT
// ==========================================

void send_record(int duration, float ate, int code)
{
    Serial.print("EVENT: <");
    Serial.print(duration);
    Serial.print(", ");
    Serial.print(ate, 2);
    Serial.print(", ");
    Serial.print(code);
    Serial.println(">");

    if (queueCount >= QUEUE_SIZE)
    {
        Serial.println("ERROR: Event queue full");
        return;
    }

    FeedingEvent &event = eventQueue[queueTail];

    event.duration = duration;
    event.ate = ate;
    event.code = code;

    generate_request_id(
        event.requestId,
        sizeof(event.requestId)
    );

    queueTail = (queueTail + 1) % QUEUE_SIZE;
    queueCount++;
    save_state();

    Serial.print("Event queued: ");
    Serial.println(event.requestId);
}

// ==========================================
// HTTP TRANSMISSION
// ==========================================

void transmit_pending_events()
{
    if (queueCount == 0)
        return;

    if (WiFi.status() != WL_CONNECTED)
        return;

    // Avoid blocking sensor measurements
    // during an active feeding session.

    if (presence ||
        sessionState == ACTIVE ||
        sessionState == WAIT_STABLE ||
        refillPending)
    {
        return;
    }

    if (millis() - lastHttpAttempt < HTTP_RETRY_TIME)
        return;

    lastHttpAttempt = millis();

    FeedingEvent &event = eventQueue[queueHead];

    BearSSL::WiFiClientSecure client;

    // Temporary laboratory testing only.
    // Certificate verification must be enabled
    // before production deployment.
    client.setInsecure();

    HTTPClient http;

    http.setTimeout(3000);

    if (!http.begin(client, serverURL))
    {
        Serial.println("HTTP initialization failed");
        return;
    }

    http.addHeader(
        "Content-Type",
        "application/json"
    );

    http.addHeader(
        "X-API-Key",
        apiKey
    );

    http.addHeader(
        "Idempotency-Key",
        event.requestId
    );

    String payload = "{";

    payload += "\"duration_s\":";
    payload += String(event.duration);

    payload += ",\"ATE_g\":";
    payload += String(event.ate, 2);

    payload += ",\"code\":";
    payload += String(event.code);

    payload += "}";

    Serial.print("Sending JSON: ");
    Serial.println(payload);

    Serial.print("Request ID: ");
    Serial.println(event.requestId);

    int httpCode = http.POST(payload);

    Serial.print("HTTP response code: ");
    Serial.println(httpCode);

    if (httpCode > 0)
    {
        String response = http.getString();

        Serial.print("Server response: ");
        Serial.println(response);
    }

    if (httpCode == 201 || httpCode == 200)
    {
        // 201 = New event inserted
        // 200 = Duplicate already recorded

        queueHead = (queueHead + 1) % QUEUE_SIZE;
        queueCount--;
        save_state();

        Serial.println("Database transmission successful");
    }
    else
    {
        // Keep the same event and request ID
        // for the next transmission attempt.

        Serial.println("Transmission failed. Will retry.");
    }

    http.end();
}

// ==========================================
// MEDIAN FILTER
// ==========================================

float median_filter(float value)
{
    medianSamples[medianIndex] = value;

    medianIndex =
        (medianIndex + 1) % MEDIAN_SAMPLES;

    if (medianCount < MEDIAN_SAMPLES)
        medianCount++;

    float sorted[MEDIAN_SAMPLES];

    for (int i = 0; i < medianCount; i++)
        sorted[i] = medianSamples[i];

    for (int i = 0; i < medianCount - 1; i++)
    {
        for (int j = i + 1; j < medianCount; j++)
        {
            if (sorted[j] < sorted[i])
            {
                float temp = sorted[i];
                sorted[i] = sorted[j];
                sorted[j] = temp;
            }
        }
    }

    return sorted[medianCount / 2];
}

// ==========================================
// READ WEIGHT
// ==========================================

void read_weight()
{
    if (!scale.is_ready())
        return;

    rawValue = scale.read() - scale.get_offset();

    float newWeight =
        rawValue / CALIBRATION_FACTOR;

    newWeight = median_filter(newWeight);

    if (!weightInitialized)
    {
        weight = newWeight;
        weightInitialized = true;
    }
    else
    {
        weight =
            FILTER_ALPHA * newWeight +
            (1.0f - FILTER_ALPHA) * weight;
    }

    // Keep the signed filter state; clamp only the reported food weight.
    float reportedWeight = fabsf(weight) < 2.0f ? 0.0f : max(0.0f, weight);

    samples[sampleIndex] = reportedWeight;

    sampleIndex =
        (sampleIndex + 1) % WEIGHT_SAMPLES;

    if (sampleCount < WEIGHT_SAMPLES)
        sampleCount++;

    float minimum = samples[0];
    float maximum = samples[0];
    float sum = 0;

    for (int i = 0; i < sampleCount; i++)
    {
        minimum = min(minimum, samples[i]);
        maximum = max(maximum, samples[i]);

        sum += samples[i];
    }

    lastWeightTime = millis();

    weightStable =
        sampleCount == WEIGHT_SAMPLES &&
        (maximum - minimum) <= STABLE_RANGE;

    if (weightStable)
    {
        stableWeight = sum / sampleCount;

        if (!presence &&
            !presenceCandidate &&
            sessionState == IDLE &&
            !refillPending)
        {
            baselineWeight = stableWeight;
            baselineValid = true;
            baselineTime = millis();
        }
    }
}

bool is_weight_stable()
{
    return weightStable &&
           millis() - lastWeightTime < 500;
}

// ==========================================
// ULTRASONIC SENSOR
// ==========================================

float read_distance()
{
    digitalWrite(TRIG_PIN, LOW);
    delayMicroseconds(2);

    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(10);

    digitalWrite(TRIG_PIN, LOW);

    unsigned long duration =
        pulseIn(ECHO_PIN, HIGH, 30000);

    if (duration == 0)
        return -1.0f;

    return duration * 0.0343f / 2.0f;
}

// ==========================================
// READ PRESENCE
// ==========================================

void read_presence()
{
    unsigned long now = millis();

    if (now - lastDistanceTime < 120)
        return;

    lastDistanceTime = now;

    distance = read_distance();

    float threshold = presence ?
        RELEASE_DISTANCE : DETECTION_DISTANCE;

    bool detected =
        distance > 0 &&
        distance <= threshold;

    if (detected != presenceCandidate)
    {
        presenceCandidate = detected;
        presenceChangeTime = now;
    }

    if (now - presenceChangeTime >= 250)
    {
        if (presence != presenceCandidate)
        {
            presence = presenceCandidate;

            Serial.println(
                presence ?
                "PET DETECTED" :
                "PET LEFT"
            );
        }
    }
}

// ==========================================
// SET OLED EVENT
// ==========================================

void set_event(const char* name,
               float grams,
               bool showWeight)
{
    lastEvent = name;
    lastEventWeight = grams;
    showEventWeight = showWeight;

    eventTime = millis();
}

// ==========================================
// FEEDING SESSION
// ==========================================

void detect_session()
{
    unsigned long now = millis();

    if (refillPending)
        return;

    switch (sessionState)
    {
        case IDLE:

            if (presence)
            {
                if (baselineValid &&
                    now - baselineTime < 3000)
                {
                    startWeight = baselineWeight;

                    sessionStart = now;
                    lastPresence = now;

                    sessionState = ACTIVE;

                    Serial.println("Session started");

                    Serial.print("Initial weight: ");
                    Serial.println(startWeight, 2);
                }
                else
                {
                    sessionState = BLOCKED;

                    Serial.println(
                        "Waiting for reliable baseline"
                    );
                }
            }

            break;

        case ACTIVE:

            if (presence)
            {
                lastPresence = now;
            }
            else if (now - lastPresence >=
                     SESSION_TIMEOUT)
            {
                settleStart = now;
                sessionState = WAIT_STABLE;
            }

            break;

        case WAIT_STABLE:

            if (presence)
            {
                lastPresence = now;
                sessionState = ACTIVE;
                break;
            }

            if (is_weight_stable())
            {
                float endWeight = stableWeight;

                float consumed =
                    startWeight - endWeight;

                int duration =
                    (lastPresence - sessionStart + 500)
                    / 1000;

                duration = max(1, duration);

                Serial.print("Final weight: ");
                Serial.println(endWeight, 2);

                Serial.print("Consumed: ");
                Serial.println(consumed, 2);

                if (consumed >= MIN_CONSUMPTION)
                {
                    set_event("ATE", consumed, true);

                    send_record(
                        duration,
                        consumed,
                        1
                    );
                }
                else
                {
                    set_event("NO EATING", 0, false);

                    Serial.println(
                        "No eating detected"
                    );
                }

                baselineValid = false;
                sessionState = IDLE;
            }
            else if (now - settleStart >=
                     SETTLE_TIMEOUT)
            {
                Serial.println(
                    "Session discarded: Unstable weight"
                );

                baselineValid = false;
                sessionState = IDLE;
            }

            break;

        case BLOCKED:

            if (!presence && !presenceCandidate && lastDistanceTime != 0)
            {
                baselineValid = false;
                sessionState = IDLE;
            }

            break;
    }
}

// ==========================================
// REFILL BUTTON
// ==========================================

void handle_refill()
{
    unsigned long now = millis();

    bool reading = digitalRead(REFILL_BUTTON);

    if (reading != lastButtonReading)
    {
        lastDebounceTime = now;
    }

    if (now - lastDebounceTime >= DEBOUNCE_TIME)
    {
        if (reading != buttonState)
        {
            buttonState = reading;

            if (buttonState == LOW &&
                !refillPending)
            {
                refillPending = true;
                refillStart = now;

                sessionState = BLOCKED;
                baselineValid = false;

                Serial.println("Refill button pressed");
            }
        }
    }

    lastButtonReading = reading;

    if (refillPending)
    {
        if (now - refillStart >= 2000 &&
            is_weight_stable())
        {
            float refillWeight = stableWeight;

            set_event(
                "REFILL",
                refillWeight,
                true
            );

            send_record(-1, refillWeight, -1);

            refillPending = false;

            sessionState =
                presence ? BLOCKED : IDLE;
        }
        else if (now - refillStart >= SETTLE_TIMEOUT)
        {
            refillPending = false;

            Serial.println(
                "Refill failed: Unstable weight"
            );

            sessionState =
                presence ? BLOCKED : IDLE;
        }
    }
}

// ==========================================
// EMPTY BOWL WARNING
// ==========================================

void check_warning()
{
    if (!weightInitialized || !is_weight_stable())
    {
        emptyCandidate = emptyBowl;
        warningChangeTime = millis();
        return;
    }

    unsigned long now = millis();

    bool candidate = emptyBowl;

    if (stableWeight <= EMPTY_WEIGHT)
    {
        candidate = true;
    }
    else if (stableWeight >= FULL_THRESHOLD)
    {
        candidate = false;
    }

    if (candidate != emptyCandidate)
    {
        emptyCandidate = candidate;
        warningChangeTime = now;
    }

    if (now - warningChangeTime >= WARNING_DELAY)
    {
        emptyBowl = emptyCandidate;
    }

    digitalWrite(
        RED_LED,
        emptyBowl ? HIGH : LOW
    );
}

// ==========================================
// OLED DISPLAY
// ==========================================

void update_oled()
{
    unsigned long now = millis();

    if (now - lastDisplayTime < 250)
        return;

    lastDisplayTime = now;

    const char* status = lastEvent;

    bool showWeight = showEventWeight;

    if (refillPending)
    {
        status = "REFILLING";
        showWeight = false;
    }
    else if (presence)
    {
        status = "PET DETECTED";
        showWeight = false;
    }
    else if (sessionState == ACTIVE ||
             sessionState == WAIT_STABLE)
    {
        status = "MEASURING";
        showWeight = false;
    }
    else if (emptyBowl && now - eventTime > 4000)
    {
        status = "NO FOOD";
        showWeight = false;
    }
    else if (strcmp(lastEvent, "READY") == 0 ||
             strcmp(lastEvent, "NO EATING") == 0)
    {
        status = "FOOD READY";
        showWeight = false;
    }

    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print("PET MONITOR");

    display.setCursor(98, 0);

    display.print(
        WiFi.status() == WL_CONNECTED ?
        "WiFi" : "OFF"
    );

    display.drawLine(
        0, 10, 127, 10, SSD1306_WHITE
    );

    display.setTextSize(
        strlen(status) > 10 ? 1 : 2
    );

    display.setCursor(0, 16);
    display.println(status);

    if (showWeight)
    {
        display.setTextSize(2);
        display.setCursor(0, 34);

        display.print(lastEventWeight, 1);
        display.println(" g");
    }
    else
    {
        display.setTextSize(1);
        display.setCursor(0, 38);

        display.print("Distance: ");

        if (distance > 0)
        {
            display.print(distance, 1);
            display.println(" cm");
        }
        else
        {
            display.println("--");
        }
    }

    display.setTextSize(1);
    display.setCursor(0, 55);

    display.print("Food: ");
    display.print(max(0.0f, weight), 1);
    display.print(" g");

    display.display();
}

// ==========================================
// SERIAL MONITOR
// ==========================================

void print_status()
{
    if (millis() - lastSerialTime < 1000)
        return;

    lastSerialTime = millis();

    Serial.print("Raw: ");
    Serial.print(rawValue);
    Serial.print(" | Tare ADC: ");
    Serial.print(scale.get_offset());

    Serial.print(" | Weight: ");
    Serial.print(max(0.0f, weight), 2);

    Serial.print(" g | Stable: ");
    Serial.print(is_weight_stable() ? "YES" : "NO");

    Serial.print(" | Distance: ");
    Serial.print(distance, 1);

    Serial.print(" cm | Presence: ");
    Serial.print(presence ? "YES" : "NO");

    Serial.print(" | Empty: ");
    Serial.print(emptyBowl ? "YES" : "NO");

    Serial.print(" | WiFi: ");
    Serial.print(
        WiFi.status() == WL_CONNECTED ?
        "OK" : "OFF"
    );

    Serial.print(" | Queue: ");
    Serial.println(queueCount);
}

// ==========================================
// SETUP
// ==========================================

void setup()
{
    Serial.begin(115200);
    delay(100);
    Serial.println("\nSmart Pet Monitor - TARE V2 - no fixed gram offset");

    pinMode(TRIG_PIN, OUTPUT);
    pinMode(ECHO_PIN, INPUT);

    pinMode(REFILL_BUTTON, INPUT_PULLUP);
    pinMode(RED_LED, OUTPUT);

    digitalWrite(TRIG_PIN, LOW);
    digitalWrite(RED_LED, LOW);

    // Generate random identifiers for this boot.

    bootId1 = os_random();
    bootId2 = os_random();

    // OLED initialization

    Wire.begin(OLED_SDA, OLED_SCL);
    Wire.setClock(100000);

    if (!display.begin(
        SSD1306_SWITCHCAPVCC,
        0x3C,
        true,
        false))
    {
        Serial.println("OLED initialization failed");

        while (1)
            delay(1000);
    }

    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(0, 15);
    display.println("Starting");
    display.display();

    // HX711 initialization

    scale.begin(HX711_DOUT, HX711_SCK);

    if (!scale.wait_ready_timeout(2000))
    {
        Serial.println("HX711 not detected");

        while (1)
            delay(1000);
    }

    EEPROM.begin(sizeof(SavedState));
    if (restore_state())
    {
        Serial.print("Restored tare offset: ");
        Serial.println(scale.get_offset());
    }
    else
    {
        Serial.println("First startup: keep bowl EMPTY...");
        delay(3000);
        scale.tare(20);
        if (save_state())
            Serial.println("Tare complete and saved");
        else
            Serial.println("Tare complete, but not saved to flash");
    }
    Serial.println("Send t with EMPTY bowl to set and save the zero point.");

    // WiFi initialization

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);

    WiFi.begin(ssid, password);

    lastWifiAttempt = millis();

    Serial.println("Connecting to WiFi...");
    Serial.println("Smart Pet Monitor Ready");

    eventTime = millis();
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop()
{
    if (Serial.available())
    {
        char command = Serial.read();
        if (command == 't' || command == 'T')
        {
            if (presence || presenceCandidate || sessionState == ACTIVE ||
                sessionState == WAIT_STABLE || refillPending)
            {
                Serial.println("Tare blocked: clear sensor and wait until idle.");
                return;
            }
            Serial.println("Taring empty bowl...");
            scale.tare(20);
            weightInitialized = false;
            weightStable = false;
            medianIndex = medianCount = sampleIndex = sampleCount = 0;
            baselineValid = false;
            sessionState = BLOCKED;
            if (save_state())
                Serial.print("Tare saved: ");
            else
                Serial.print("Tare NOT saved (RAM only): ");
            Serial.println(scale.get_offset());
        }
    }
    check_wifi();

    read_presence();

    read_weight();

    handle_refill();

    detect_session();

    check_warning();

    update_oled();

    print_status();

    transmit_pending_events();

    delay(5);
}