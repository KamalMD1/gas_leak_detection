/*
 * LPG/Gas Leak Detector with IoT (Email) Alert
 * Target Hardware: ESP32 DevKit V1
 * Sensor: MQ-5 (LPG/Natural Gas)
 * File format: Standard C++ (.cpp) for ESP32 Arduino framework (PlatformIO/Arduino IDE 2)
 *
 * Requirements: Install "ESP Mail Client" by Mobizt
 * IMPORTANT: For Gmail SMTP, you must generate an 'App Password'.
 *
 * KEY DIFFERENCES vs .ino:
 *  - #include <Arduino.h> is mandatory here; .ino files inject it silently.
 *  - All function prototypes must be declared explicitly; .ino auto-generates them.
 *  - extern "C" main() bootstraps the Arduino runtime (setup/loop) explicitly.
 *    In PlatformIO this is handled by the framework — remove main() if your
 *    build system already provides it (e.g. you have a separate main.cpp).
 */

// ------------------------------------------------------------
// SECTION 1 — Includes
// #include <Arduino.h> is MANDATORY in .cpp; .ino files inject it automatically.
// Without it, pinMode(), digitalWrite(), Serial, millis() etc. are all undefined.
// ------------------------------------------------------------
#include <Arduino.h>
#include <WiFi.h>
#include <ESP_Mail_Client.h>

// ------------------------------------------------------------
// SECTION 2 — Pin Definitions
// ------------------------------------------------------------
#define MQ5_ANALOG_PIN    34  // GPIO34 (ADC1_CH6) — reads MQ-5 sensor voltage
#define GREEN_LED_PIN      2  // GPIO2  — ON when system is SAFE
#define RED_LED_PIN        4  // GPIO4  — FLASHES when system is in DANGER
#define BUZZER_PIN         5  // GPIO5  — ACTIVE on DANGER

// ------------------------------------------------------------
// SECTION 3 — Engineering Calibration
// NOTE: MQ-series gas sensors need 24-48 hours of "burn-in" for accuracy.
// GAS_DANGER_THRESHOLD is an abstract ADC integer (0-4095).
// Calibrate against your environment: higher = less sensitive, lower = more sensitive.
// ------------------------------------------------------------
static int GAS_DANGER_THRESHOLD = 800;

// ------------------------------------------------------------
// SECTION 4 — Wi-Fi & SMTP Credentials  (REPLACE PLACEHOLDERS)
// ------------------------------------------------------------
#define WIFI_SSID        "YOUR_WIFI_NAME_HERE"
#define WIFI_PASSWORD    "YOUR_WIFI_PASSWORD_HERE"

// SMTP configuration
// Port 465 = Implicit SSL  →  session.secure.startTLS = false  (set in sendEmailAlert)
// Port 587 = STARTTLS      →  session.secure.startTLS = true   (swap both if needed)
#define SMTP_HOST        "smtp.gmail.com"
#define SMTP_PORT        465

// Gmail sender — use an App Password, NOT your Google account password
#define AUTHOR_EMAIL     "YOUR_SENDER_EMAIL@gmail.com"
#define AUTHOR_PASSWORD  "YOUR_GMAIL_APP_PASSWORD_HERE"

// Alert recipient
#define RECIPIENT_EMAIL  "YOUR_RECIPIENT_EMAIL@domain.com"

// SECTION 5 — Global State
static SMTPSession smtp;

static bool emailSentFlag = false;

// Tracks the current safety state to avoid redundant serial prints.
static bool systemIsSafe = true;

//Declared at file scope so it persists correctly across loop() calls
//and is not re-initialised to 0 each time the danger branch is entered.
static unsigned long lastFlashTime = 0;

// SECTION 6 — Function Prototypes
// MANDATORY in .cpp — the .ino build system auto-generates these; we must not.
void setup();
void loop();
void sendEmailAlert(int gasLevel);
void reconnectWiFi();


// SECTION 7 — Arduino Runtime Bootstrap
//
// In a standard .ino project the Arduino framework provides main() for you.
// In a .cpp file you must either:
//   (a) Provide main() yourself (shown below), OR
//   (b) Use PlatformIO, which injects its own main() — in that case DELETE
//       the main() function below to avoid a "multiple definition" linker error.
//
// The implementation below mirrors the Arduino framework's own main.cpp exactly.
extern "C" int app_main() {
    initArduino();   // Initialises the Arduino HAL (timers, serial, etc.)
    setup();
    while (true) {
        loop();
    }
    return 0;
}

// SECTION 8 — setup()
// Runs once on power-on / reset.
void setup() {
    Serial.begin(115200);
    Serial.println("\n--- Initiating LPG Safety System v2 (C++) ---");

    // FIX 5: Set ADC attenuation to ADC_11db BEFORE the first analogRead.
    //        Default attenuation on GPIO34 is 0dB, which only covers 0-~1V.
    //        ADC_11db extends the input range to the full 0-3.3V, so the
    //        entire MQ-5 output voltage swing maps correctly across 0-4095.
    analogSetPinAttenuation(MQ5_ANALOG_PIN, ADC_11db);

    // Configure pins
    pinMode(MQ5_ANALOG_PIN, INPUT);
    pinMode(GREEN_LED_PIN,  OUTPUT);
    pinMode(RED_LED_PIN,    OUTPUT);
    pinMode(BUZZER_PIN,     OUTPUT);

    // Set initial safe hardware state
    digitalWrite(GREEN_LED_PIN, HIGH);  // Green ON  — system powered & safe
    digitalWrite(RED_LED_PIN,   LOW);   // Red OFF
    digitalWrite(BUZZER_PIN,    LOW);   // Buzzer OFF

    // Connect to Wi-Fi
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to Wi-Fi");
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.println("\nWi-Fi Connected.");
    Serial.print("IP Address: ");
    Serial.println(WiFi.localIP());
}

// SECTION 9 — loop()
// Runs repeatedly after setup() returns.
void loop() {

    // FIX: Wi-Fi watchdog, non-blocking check on every cycle.
    //        reconnectWiFi() attempts for up to 5 seconds then yields control,
    //        so the buzzer and LEDs are never blocked for longer than 5s.
    if (WiFi.status() != WL_CONNECTED) {
        reconnectWiFi();
    }

    // Read sensor — FIX 5 ensures full 0-3.3V maps to 0-4095 correctly
    int rawGasValue = analogRead(MQ5_ANALOG_PIN);

    Serial.print("Gas Level (0-4095): ");
    Serial.println(rawGasValue);

    // ── DANGER branch ──────────────────────────────────────
    if (rawGasValue >= GAS_DANGER_THRESHOLD) {

        if (systemIsSafe) {
            // Transition: safe → danger
            Serial.println("!!! ALERT: LPG LEAK DETECTED !!!");
            systemIsSafe = false;
        }

        // Immediate local hardware alert
        digitalWrite(GREEN_LED_PIN, LOW);
        digitalWrite(BUZZER_PIN,    HIGH);

        //Non-blocking LED flash.
        //   lastFlashTime is file-scope (FIX 3), so it isn't reset each iteration.
        //   The 10ms loop delay (FIX 6) is small enough not to cause visible drift
        //   against this 250ms toggle interval.
        if (millis() - lastFlashTime > 250) {
            lastFlashTime = millis();
            digitalWrite(RED_LED_PIN, !digitalRead(RED_LED_PIN));
        }

        // FIX 1: Remote alert — attempted only when Wi-Fi is up and no
        //         confirmed-successful send has occurred this danger event.
        //         sendEmailAlert() sets emailSentFlag = true only on success,
        //         so a failed send is automatically retried next cycle.
        if (!emailSentFlag && WiFi.status() == WL_CONNECTED) {
            sendEmailAlert(rawGasValue);
        }

    // ── SAFE branch ────────────────────────────────────────
    } else {

        if (!systemIsSafe) {
            // Transition: danger → safe
            Serial.println("Gas level returned to safe range. System reset.");
            systemIsSafe  = true;
            emailSentFlag = false;  // Arm the email alert for the next danger event
        }

        // Restore safe hardware state
        digitalWrite(GREEN_LED_PIN, HIGH);
        digitalWrite(RED_LED_PIN,   LOW);
        digitalWrite(BUZZER_PIN,    LOW);
    }

    // FIX 6: 10ms instead of 100ms — small enough not to disrupt the
    //         250ms LED flash interval, while still stabilising ADC readings.
    delay(10);
}
// SECTION 10 — reconnectWiFi()
// FIX 4: Called from loop() on dropout. Blocks for up to 5 seconds,
//         then returns so the safety hardware loop resumes immediately.
void reconnectWiFi() {
    Serial.println("[WiFi] Connection lost. Attempting reconnect...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    unsigned long startAttempt = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - startAttempt) < 5000UL) {
        delay(500);
        Serial.print(".");
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\n[WiFi] Reconnected successfully.");
    } else {
        Serial.println("\n[WiFi] Reconnect failed. Will retry next loop cycle.");
    }
}

// SECTION 11 — sendEmailAlert()
// FIX 1: emailSentFlag set TRUE only on confirmed success — never pre-emptively.
// FIX 2: session.secure.startTLS explicitly set to match the chosen SMTP port.
//         Port 465 = implicit SSL (startTLS = false).
//         Port 587 = STARTTLS    (startTLS = true)  — change both if you switch.
void sendEmailAlert(int gasLevel) {
    Serial.println("[Email] Attempting to send alert...");

    // FIX 2: Explicit SSL mode configuration
    ESP_Mail_Session session;
    session.server.host_name  = SMTP_HOST;
    session.server.port       = SMTP_PORT;
    session.login.email       = AUTHOR_EMAIL;
    session.login.password    = AUTHOR_PASSWORD;
    session.login.user_domain = "";
    session.secure.startTLS   = false;  // false = implicit SSL for port 465

    // Build message
    SMTP_Message message;
    message.sender.name  = "Lebanon Gas Detector";
    message.sender.email = AUTHOR_EMAIL;
    message.subject      = "CRITICAL ALERT: LPG Leak Detected!";
    message.addRecipient("Homeowner", RECIPIENT_EMAIL);

    String textMsg  = "CRITICAL SAFETY ALERT!\n\n";
    textMsg += "Your IoT Gas Detector has identified an LPG leak.\n";
    textMsg += "Detected raw gas level : ";
    textMsg += gasLevel;
    textMsg += " / 4095  (Danger threshold: ";
    textMsg += GAS_DANGER_THRESHOLD;
    textMsg += ").\n\n";
    textMsg += "ACTION REQUIRED: Evacuate the area and close the main valve immediately.";
    message.text.content = textMsg.c_str();

    // Attempt SMTP connection
    if (!smtp.connect(&session)) {
        Serial.print("[Email] SMTP connection failed: ");
        Serial.println(smtp.errorReason());
        // FIX 1: Connection failed — leave emailSentFlag FALSE so loop() retries
        return;
    }

    // Attempt send
    if (!MailClient.sendMail(&smtp, &message)) {
        Serial.print("[Email] Send failed: ");
        Serial.println(smtp.errorReason());
        // FIX 1: Send failed — leave emailSentFlag FALSE so loop() retries
    } else {
        Serial.println("[Email] Alert sent successfully!");
        // FIX 1: Only set the flag TRUE here, after confirmed success
        emailSentFlag = true;
    }
}
