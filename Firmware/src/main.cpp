
#include <Arduino.h>
#include <SPI.h>
#include <SD.h>

// ---- SD card configuration -------------------------------------------

#define SPI_MISO  1
#define SPI_SCK   2
#define SPI_CS    41
#define SPI_MOSI  42

#define SD_SPI_FREQUENCY  40000000
#define LOG_FILENAME      "/datalog.csv"
#define FLUSH_INTERVAL_MS 1000

// ---- Button / status LED configuration --------------------------------

#define BUTTON_PIN            18
#define BUTTON_DEBOUNCE_MS    50

#define STATUS_LED_PIN        PIN_NEOPIXEL   // GPIO48, onboard WS2812
#define STATUS_LED_BRIGHTNESS 64             // 0-255 (~25%)

// ---- Logging state ----------------------------------------------------

volatile bool loggingEnabled = false;        // starts disabled

SPIClass sdSPI(HSPI);
File logFile;

// ---- ADC configuration -----------------------------------------------

#define ADC_CHANNELS       4
#define ADC_RESOLUTION     12
#define ADC_MAX_VALUE      ((1UL << ADC_RESOLUTION) - 1)
#define ADC_REFERENCE_mV   3300

const uint8_t ADC_PINS[ADC_CHANNELS] = {
    4, 5, 6, 7
};

// Independent frequency for each channel
const uint16_t ADC_FREQUENCY[ADC_CHANNELS] = {
    1000, 200, 50, 10
};

// ---- Timer configuration ---------------------------------------------

#define TIMER_FREQUENCY_HZ  1000
#define TIMER_INTERVAL_US   1000

hw_timer_t *loggerTimer = NULL;

// ---- Sampling event queue --------------------------------------------
struct SampleEvent {
    uint32_t timestamp;  // Scheduled timer timestamp (ms)
    uint8_t mask;        // ADC channels due for sampling
};

struct SampleRecord {
    uint32_t timestamp;  // Actual acquisition timestamp (ms)
    uint16_t values[ADC_CHANNELS];
    uint8_t mask;
};

QueueHandle_t sampleQueue = NULL;   // Timer -> acquisition
QueueHandle_t storageQueue = NULL;  // Acquisition -> storage

uint16_t sampleInterval[ADC_CHANNELS];

uint32_t droppedStorageRecords = 0;


// ---- Conversion -------------------------------------------------------

uint16_t adc_to_mV(uint16_t adcValue) {

    return (uint32_t)adcValue *
           ADC_REFERENCE_mV / ADC_MAX_VALUE;
}

// ---- Button and status LED --------------------------------------------

void status_led_update() {

    neopixelWrite(
        STATUS_LED_PIN,
        0,
        loggingEnabled ? STATUS_LED_BRIGHTNESS : 0,
        0
    );
}

void button_setup() {

    pinMode(BUTTON_PIN, INPUT);   // external pull-up fitted
}

void button_poll() {

    static bool stable = HIGH;
    static bool reading = HIGH;
    static uint32_t changedAt = 0;
    static bool initialized = false;

    if (!initialized) {

        stable = reading = digitalRead(BUTTON_PIN);
        changedAt = millis();
        initialized = true;
    }

    bool now = digitalRead(BUTTON_PIN);

    if (now != reading) {

        reading = now;
        changedAt = millis();
    }

    if (millis() - changedAt >= BUTTON_DEBOUNCE_MS &&
        reading != stable) {

        stable = reading;

        if (stable == LOW) {          // press = active LOW

            loggingEnabled = !loggingEnabled;

            status_led_update();

            Serial.printf(
                "Logging %s\n",
                loggingEnabled ? "ENABLED" : "DISABLED"
            );
        }
    }
}

// ---- SD setup ---------------------------------------------------------

void sd_setup() {

    sdSPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, SPI_CS);

    if (!SD.begin(SPI_CS, sdSPI, SD_SPI_FREQUENCY)) {
        Serial.println("SD card initialisation failed!");
        while (true) delay(1000);
    }

    logFile = SD.open(LOG_FILENAME, FILE_APPEND);

    if (!logFile) {
        Serial.println("Failed to open log file!");
        while (true) delay(1000);
    }

    if (logFile.size() == 0) {

        logFile.println(
            "time_ms,adc1_mV,adc2_mV,adc3_mV,adc4_mV"
        );

        logFile.flush();
    }

    Serial.println("SD card ready");
}

// ---- Logger setup -----------------------------------------------------
void logger_setup() {
    analogReadResolution(ADC_RESOLUTION);

    for (int i = 0; i < ADC_CHANNELS; i++) {
        if (ADC_FREQUENCY[i] == 0 ||
            TIMER_FREQUENCY_HZ % ADC_FREQUENCY[i] != 0) {
            Serial.println("Invalid ADC frequency configuration!");
            return;
        }

        sampleInterval[i] =
            TIMER_FREQUENCY_HZ / ADC_FREQUENCY[i];
    }

    // Timer events waiting for ADC acquisition
    sampleQueue = xQueueCreate(256, sizeof(SampleEvent));

    // Completed readings waiting for SD storage
    storageQueue = xQueueCreate(2048, sizeof(SampleRecord));

    if (sampleQueue == NULL || storageQueue == NULL) {
        Serial.println("Failed to create logger queues!");
        return;
    }

    Serial.println("Logger queues initialised.");
}


void acquisition_task(void *parameter) {
    SampleEvent event;

    while (true) {
        if (xQueueReceive(sampleQueue, &event, portMAX_DELAY) == pdTRUE) {

            SampleRecord record = {};
            record.mask = event.mask;

            // Read only the channels scheduled for this event
            for (int i = 0; i < ADC_CHANNELS; i++) {
                if (event.mask & (1 << i)) {
                    uint16_t rawValue = analogRead(ADC_PINS[i]);

                    record.values[i] = adc_to_mV(rawValue);
                }
            }

            // Timestamp when the ADC acquisition completed
            record.timestamp = millis();

            // Pass completed readings to storage task
            if (xQueueSend(storageQueue, &record, 0) != pdTRUE) {
                droppedStorageRecords++;
            }
        }
    }
}



void storage_task(void *parameter) {
    SampleRecord record;

    uint32_t lastFlushTime = millis();
    bool dirty = false;

    while (true) {

        if (xQueueReceive(storageQueue, &record,
                          pdMS_TO_TICKS(10)) == pdTRUE) {

            char fields[ADC_CHANNELS][12];

            for (int i = 0; i < ADC_CHANNELS; i++) {
                if (record.mask & (1 << i)) {
                    snprintf(fields[i], sizeof(fields[i]),
                             "%u", record.values[i]);
                } else {
                    fields[i][0] = '\0';
                }
            }

            logFile.printf("%lu,%s,%s,%s,%s\n",
                           (unsigned long)record.timestamp,
                           fields[0],
                           fields[1],
                           fields[2],
                           fields[3]);

            dirty = true;
        }

        uint32_t now = millis();

        bool queueEmpty =
            uxQueueMessagesWaiting(storageQueue) == 0;

        bool flushDue =
            now - lastFlushTime >= FLUSH_INTERVAL_MS;

        // Flush periodically, or when logging stops and
        // all completed records have been written.
        if (dirty && (flushDue || (!loggingEnabled && queueEmpty))) {
            logFile.flush();

            dirty = false;
            lastFlushTime = now;
        }
    }
}



// ---- Timer interrupt --------------------------------------------------

void IRAM_ATTR logger_timer_isr() {

    static uint32_t ticks = 0;

    BaseType_t higherPriorityTaskWoken = pdFALSE;

    ticks++;

    if (!loggingEnabled) {
        return;
    }

    uint8_t mask = 0;

    for (int i = 0; i < ADC_CHANNELS; i++) {

        if (ticks % sampleInterval[i] == 0) {
            mask |= (1 << i);
        }
    }

    if (mask != 0) {

        SampleEvent event = {
            .timestamp = ticks,
            .mask = mask
        };

        xQueueSendFromISR(
            sampleQueue,
            &event,
            &higherPriorityTaskWoken
        );
    }

    if (higherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}

// ---- Timer start ------------------------------------------------------

void logger_timer_start() {

    // 80 MHz / 80 = 1 MHz timer clock
    loggerTimer = timerBegin(0, 80, true);

    if (loggerTimer == NULL) {
        Serial.println("Timer initialisation failed!");
        while (true) delay(1000);
    }

    timerAttachInterrupt(
        loggerTimer,
        &logger_timer_isr,
        true
    );

    timerAlarmWrite(
        loggerTimer,
        TIMER_INTERVAL_US,
        true
    );

    timerAlarmEnable(loggerTimer);

    Serial.println("Logger timer started");
}

// ---- Logger task ------------------------------------------------------

void logger_task(void *parameter) {

    SampleEvent event;

    uint32_t lastFlushTime = millis();

    bool dirty = false;

    while (true) {

        if (xQueueReceive(
            sampleQueue,
            &event,
            pdMS_TO_TICKS(10)
        ) == pdTRUE && loggingEnabled) {

            uint16_t adcValues[ADC_CHANNELS] = {0};

            // Read scheduled ADC channels
            for (int i = 0; i < ADC_CHANNELS; i++) {

                if (event.mask & (1 << i)) {

                    adcValues[i] = adc_to_mV(
                        analogRead(ADC_PINS[i])
                    );
                }
            }

            // Prepare CSV fields
            char fields[ADC_CHANNELS][12];

            for (int i = 0; i < ADC_CHANNELS; i++) {

                if (event.mask & (1 << i)) {

                    snprintf(
                        fields[i],
                        sizeof(fields[i]),
                        "%u",
                        adcValues[i]
                    );
                }
                else {
                    fields[i][0] = '\0';
                }
            }

            // Write CSV record
            logFile.printf(
                "%lu,%s,%s,%s,%s\n",
                event.timestamp,
                fields[0],
                fields[1],
                fields[2],
                fields[3]
            );

            dirty = true;
        }

        // Flush when disabled or periodically while logging
        if (dirty && (!loggingEnabled ||
            millis() - lastFlushTime >= FLUSH_INTERVAL_MS)) {

            logFile.flush();

            dirty = false;

            lastFlushTime = millis();
        }
    }
}

// ---- Logger start -----------------------------------------------------


void logger_start() {
    if (sampleQueue == NULL || storageQueue == NULL) {
        Serial.println("Logger queues unavailable. Logger not started.");
        return;
    }

    // Storage task: lower priority
    xTaskCreatePinnedToCore(
        storage_task,
        "StorageTask",
        8192,
        NULL,
        1,
        NULL,
        1
    );

    // Acquisition task: higher priority
    xTaskCreatePinnedToCore(
        acquisition_task,
        "AcquisitionTask",
        4096,
        NULL,
        3,
        NULL,
        1
    );

    // Start hardware timer only after tasks are created
    loggerTimer = timerBegin(0, 80, true);

    timerAttachInterrupt(loggerTimer, &logger_timer_isr, true);
    timerAlarmWrite(loggerTimer, TIMER_INTERVAL_US, true);
    timerAlarmEnable(loggerTimer);

    Serial.println("Logger started.");
}


// ---- Arduino setup ----------------------------------------------------

void setup() {

    Serial.begin(115200);
    delay(1000);

    button_setup();
    status_led_update();     // LED off, logging disabled

    sd_setup();
    logger_setup();
    logger_start();
}

void loop() {

    button_poll();
    delay(5);
}
