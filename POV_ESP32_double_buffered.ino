#include <Arduino.h>
#include <Adafruit_DotStar.h>
#include <SPI.h>
#include <FS.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>


// ================= CONFIGURATION =================

#define NUM_LEDS    129
#define DIVISIONS   600
#define STRIPS      6  // Total blades on fan
#define BOARD_STRIPS 2  // Only two strips stored on each ESP32
#define CACHE_DIVS 8
#define LED_PIN     2
#define HALL_PIN    27
#define ACK_PIN     19
#define BOARD_ID    2  // Change ONLY this to 1, 2, or 3 for each ESP32

#if BOARD_ID < 1 || BOARD_ID > 3
#error "BOARD_ID must be 1, 2, or 3"
#endif

#define FORMAT_LITTLEFS_ON_BOOT 1 // 1: erase on every startup; 0: preserve images
#define RX_TIMEOUT 5000
SPIClass vspi(VSPI);
SPIClass hspi(HSPI);
#if BOARD_ID == 1
  const int inda = 0;
  const int indb = 3;

#elif BOARD_ID == 2
  const int inda = 1;
  const int indb = 4;

#elif BOARD_ID == 3
  const int inda = 2;
  const int indb = 5;
#endif


const size_t STRIP_SIZE = NUM_LEDS * 3;
const size_t SLICE_SIZE = BOARD_STRIPS * STRIP_SIZE; // Compact board image: [A][B] each division
const size_t EXPECTED_IMAGE_SIZE = (size_t)DIVISIONS * SLICE_SIZE;
// Two blocks of 8 divisions (8 * 774 = 6,192 bytes each).
// All shared cache metadata is protected by cacheMutex.
struct CacheBlock {
  uint8_t data[CACHE_DIVS * SLICE_SIZE];
  uint16_t start = 0;
  uint16_t count = 0;
  bool ready = false;
  bool loading = false;
};

static CacheBlock cacheBlocks[2];
static SemaphoreHandle_t cacheMutex = nullptr;
static TaskHandle_t cacheTaskHandle = nullptr;
static int8_t activeCache = -1;  // -1: none selected yet
static bool cacheEnabled = false;
static bool cacheWorkerPaused = true;
static bool cacheRequestValid = false;
static uint16_t cacheRequestedStart = 0;

// Statistics: loader updates these from Core 0, display reads on Core 1.
static uint32_t cacheLoadCount = 0;
static uint32_t cacheLoadTotalUs = 0;
static uint32_t cacheLoadMaxUs = 0;
static uint32_t cacheLoadErrors = 0;
static uint32_t cacheMissCount = 0;

// ================= GLOBAL VARIABLES =================

// LED strips
Adafruit_DotStar stripa(NUM_LEDS, DOTSTAR_BGR, &vspi);
Adafruit_DotStar stripb(NUM_LEDS, DOTSTAR_BGR, &hspi);

// Image display variables
File imageFile;
int32_t lastDisplayedDiv = -1;


// UART variables
uint8_t rxBuffer[4096];
uint32_t imageSize = 0;
uint32_t received = 0;


// Hall sensor variables
volatile uint32_t last_pulse_us = 0;
volatile uint32_t period_us = 0;
volatile uint32_t interruptCount = 0;
volatile uint32_t VinterruptCount = 0;

const uint32_t DEBOUNCE_US = 400000;
const float ANGLE_OFFSET_DEG = 80.0f;

// ================= DOUBLE-BUFFERED CACHE =================


// Must be called while reader is paused (or before task is created).
void invalidateImageCache() {
  if (cacheMutex) xSemaphoreTake(cacheMutex, portMAX_DELAY);
  for (int i = 0; i < 2; ++i) {
    cacheBlocks[i].ready = false;
    cacheBlocks[i].loading = false;
    cacheBlocks[i].count = 0;
  }
  activeCache = -1;
  cacheRequestValid = false;
  if (cacheMutex) xSemaphoreGive(cacheMutex);
}

static uint16_t blockStartFor(uint16_t div) {
  return (div / CACHE_DIVS) * CACHE_DIVS;
}

// The active display division runs BACKWARDS (see updateDisplay), so preload
// the previous block, NOT the subsequent block. Wrap 0 -> last block.
static uint16_t previousBlockStart(uint16_t start) {
  if (start >= CACHE_DIVS) return start - CACHE_DIVS;
  return blockStartFor(DIVISIONS - 1);
}

// Called ONLY while cacheMutex is held.
static void requestBlockLocked(uint16_t start) {
  if (!cacheEnabled) return;
  for (int i = 0; i < 2; i++) {
    if (cacheBlocks[i].start == start &&
        (cacheBlocks[i].ready || cacheBlocks[i].loading)) return;
  }
  if (cacheRequestValid && cacheRequestedStart == start) return;
  cacheRequestedStart = start;
  cacheRequestValid = true;
  if (cacheTaskHandle) xTaskNotifyGive(cacheTaskHandle);
}

// Dedicated LittleFS reader. Keep its own File handle: never share the
// main task's imageFile, because seek() changes file position.
static void cacheReaderTask(void *arg) {
  File readFile;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
      xSemaphoreTake(cacheMutex, portMAX_DELAY);
      bool enabled = cacheEnabled;
      if (!enabled) {
        xSemaphoreGive(cacheMutex);
        if (readFile) readFile.close();
        xSemaphoreTake(cacheMutex, portMAX_DELAY);
        cacheWorkerPaused = true;  // publish only AFTER closing file
        xSemaphoreGive(cacheMutex);
        break;
      }
      cacheWorkerPaused = false;
      if (!cacheRequestValid) {
        xSemaphoreGive(cacheMutex);
        break;
      }

      uint16_t start = cacheRequestedStart;
      cacheRequestValid = false;
      bool alreadyReady = false;
      for (int i = 0; i < 2; ++i) {
        if (cacheBlocks[i].ready && cacheBlocks[i].start == start) {
          alreadyReady = true;
        }
      }
      if (alreadyReady) {
        xSemaphoreGive(cacheMutex);
        continue;
      }

      // Never touch the buffer currently being displayed.
      int slot = (activeCache == 0) ? 1 : 0;
      CacheBlock &block = cacheBlocks[slot];
      block.ready = false;
      block.loading = true;
      block.start = start;
      uint16_t count = (DIVISIONS - start < CACHE_DIVS)
                           ? (DIVISIONS - start) : CACHE_DIVS;
      xSemaphoreGive(cacheMutex);

      uint32_t t0 = micros();
      if (!readFile) readFile = LittleFS.open("/image.bin", "r");
      size_t offset = (size_t)start * SLICE_SIZE;
      size_t amount = (size_t)count * SLICE_SIZE;
      bool ok = readFile &&
                (offset + amount <= readFile.size()) &&
                readFile.seek(offset) &&
                (readFile.read(block.data, amount) == amount);
      uint32_t dt = micros() - t0;

      xSemaphoreTake(cacheMutex, portMAX_DELAY);
      block.loading = false;
      if (ok && cacheEnabled) {
        block.count = count;
        block.ready = true;  // publish only AFTER entire read is finished
        cacheLoadCount++;
        cacheLoadTotalUs += dt;
        if (dt > cacheLoadMaxUs) cacheLoadMaxUs = dt;
      } else {
        block.ready = false;
        cacheLoadErrors++;
      }
      xSemaphoreGive(cacheMutex);

      // If another block was requested during this read, handle it now.
      // Otherwise the task sleeps until the display requests new data.
    }
  }
}

// Temporarily stop the reader before overwriting /image.bin.
// Also close the reader's File handle, not just pause the scheduler.
static void pauseCacheReader() {
  if (!cacheTaskHandle) return;
  xSemaphoreTake(cacheMutex, portMAX_DELAY);
  cacheEnabled = false;
  cacheRequestValid = false;
  xSemaphoreGive(cacheMutex);
  xTaskNotifyGive(cacheTaskHandle);

  for (;;) {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    bool stopped = cacheWorkerPaused;
    xSemaphoreGive(cacheMutex);
    if (stopped) break;
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

static void resumeCacheReader() {
  invalidateImageCache();
  if (!cacheTaskHandle) return;
  xSemaphoreTake(cacheMutex, portMAX_DELAY);
  cacheEnabled = (bool)imageFile;
  cacheWorkerPaused = !cacheEnabled;
  xSemaphoreGive(cacheMutex);
  xTaskNotifyGive(cacheTaskHandle);
}

// ================= HALL INTERRUPT =================

IRAM_ATTR void hallISR() {
  interruptCount++;

  uint32_t now = micros();
  uint32_t dt = now - last_pulse_us;
  

  if (dt > DEBOUNCE_US) {
    VinterruptCount++;
    if (period_us == 0) {
      period_us = dt;
    }
    else {
      period_us = dt;
    }
    last_pulse_us = now;
  }
}


// ================= FILE MANAGEMENT =================

bool openImage() {

  // Close previously opened image
  if (imageFile) {
    imageFile.close();
  }

  lastDisplayedDiv = -1;
  invalidateImageCache(); // Prevent displaying stale cached bytes after an upload

  // Open stored image for reading
  imageFile = LittleFS.open("/image.bin", "r");

  if (!imageFile) {
    Serial.println("No image available");
    return false;
  }

  // An old six-blade file is not compatible with the new two-blade layout.
  if (imageFile.size() != EXPECTED_IMAGE_SIZE) {
    Serial.printf("Image size mismatch: stored %lu, expected %lu\n",
                  (unsigned long)imageFile.size(),
                  (unsigned long)EXPECTED_IMAGE_SIZE);
    imageFile.close();
    return false;
  }

  Serial.print("Image opened. File size: ");
  Serial.println(imageFile.size());

  return true;
}


// ================= IMAGE RECEIVER =================


// Read exactly one UART payload chunk. A timeout means packet framing may be lost.
bool readPayloadChunk(uint8_t *buffer, size_t expected) {
  size_t chunkReceived = 0;
  unsigned long lastByteTime = millis();

  while (chunkReceived < expected) {
    int availableBytes = Serial2.available();
    if (availableBytes > 0) {
      size_t toRead = min((size_t)availableBytes, expected - chunkReceived);
      size_t n = Serial2.readBytes(buffer + chunkReceived, toRead);
      if (n > 0) {
        chunkReceived += n;
        lastByteTime = millis();
      }
    } else {
      yield();
    }

    if (millis() - lastByteTime >= RX_TIMEOUT) {
      return false;
    }
  }

  return true;
}

void receiveImage() {
  // Packet format: [4-byte little-endian payload size][1-byte BOARD_ID][RGB payload]
  uint32_t incomingSize = 0;
  uint8_t targetBoard = 0;

  if (Serial2.readBytes((uint8_t*)&incomingSize, sizeof(incomingSize))
      != sizeof(incomingSize)) {
    Serial.println("Incomplete size header");
    return;
  }

  if (Serial2.readBytes(&targetBoard, sizeof(targetBoard))
      != sizeof(targetBoard)) {
    Serial.println("Incomplete board ID header");
    return;
  }

  if (incomingSize == 0) {
    Serial.println("Invalid incoming image size");
    return;
  }

  bool isMyImage = (targetBoard == BOARD_ID);
  Serial.printf("Incoming image: board %u, size %lu, this board %u\n",
                (unsigned int)targetBoard, (unsigned long)incomingSize,
                (unsigned int)BOARD_ID);

  // Reject wrong-sized payloads for this board without replacing its old image.
  // We still consume the bytes that arrive to avoid leaving them in UART RX.
  bool validSize = (incomingSize == EXPECTED_IMAGE_SIZE);
  bool saveImage = isMyImage && validSize;
  if (isMyImage && !validSize) {
    Serial.printf("Wrong payload size for this firmware: expected %lu\n",
                  (unsigned long)EXPECTED_IMAGE_SIZE);
  }

  File file;
  if (saveImage) {
    // Only the targeted board should close/replace its image.
    if (imageFile) imageFile.close();
    invalidateImageCache();
    file = LittleFS.open("/image.bin", "w");
    if (!file) {
      Serial.println("Failed to open image.bin");
      openImage();
      saveImage = false; // No ACK: Pi will report failed transfer.
    }
  }

  received = 0;
  bool transmissionFailed = false;

  while (received < incomingSize) {
    size_t expected = min((uint32_t)sizeof(rxBuffer), incomingSize - received);

    if (!readPayloadChunk(rxBuffer, expected)) {
      transmissionFailed = true;
      Serial.println("UART payload timeout; sender and receivers may be out of sync");
      break;
    }

    if (saveImage) {
      size_t written = file.write(rxBuffer, expected);
      if (written != expected) {
        Serial.println("FILE WRITE ERROR");
        transmissionFailed = true;
        break;
      }
    }

    received += expected;

    if (saveImage) {
      Serial.print("Stored: ");
      Serial.println(received);

      // Preserve the existing per-chunk ACK for the addressed ESP32 ONLY.
      digitalWrite(ACK_PIN, HIGH);
      delay(15);
      digitalWrite(ACK_PIN, LOW);
    }
    // Other boards consume/discard every byte, never write, never ACK.
  }

  if (file) file.close();

  if (!isMyImage) {
    Serial.printf("Discarded packet for board %u (%lu of %lu bytes)\n",
                  (unsigned int)targetBoard, (unsigned long)received,
                  (unsigned long)incomingSize);
    return; // Keep current image open and continue displaying it.
  }

  if (!saveImage) {
    Serial.println("Rejected image; no ACK sent");
    return;
  }

  if (!transmissionFailed) {
    File checkFile = LittleFS.open("/image.bin", "r");
    if (!checkFile || checkFile.size() != incomingSize) {
      transmissionFailed = true;
    } else {
      digitalWrite(LED_PIN, HIGH);
      delay(15);
      digitalWrite(LED_PIN, LOW);
    }
    if (checkFile) checkFile.close();
  }

  if (transmissionFailed) {
    digitalWrite(ACK_PIN, LOW);
    LittleFS.remove("/image.bin");
    while (Serial2.available() > 0) Serial2.read();
    Serial.println("Transmission failed; awaiting a fresh transfer");
  } else {
    Serial.println("IMAGE RECEIVED AND VERIFIED");
    openImage();
  }

  received = 0;
  imageSize = 0;
}


// ================= IMAGE DISPLAY =================

static inline uint32_t color32(uint8_t r, uint8_t g, uint8_t b) {
  return ((uint32_t)r << 16) |
         ((uint32_t)g << 8) |
         (uint32_t)b;
}


void displayDivision(uint16_t div) {
  if (!imageFile || div >= DIVISIONS || div == lastDisplayedDiv) return;
  uint32_t divisionStart = micros();
  static int32_t lastMissedDiv = -1; // Avoid counting repeated retries of same division

  Adafruit_DotStar* strips[2] = {&stripa, &stripb};

  // Verify destination buffers exist
  if (!stripa.getPixels() || !stripb.getPixels()) return;

  // Locate a READY cache block, or request it asynchronously.
  xSemaphoreTake(cacheMutex, portMAX_DELAY);
  int slot = -1;

  for (int i = 0; i < 2; i++) {
    if (cacheBlocks[i].ready &&
        div >= cacheBlocks[i].start &&
        div < cacheBlocks[i].start + cacheBlocks[i].count) {
      slot = i;
      break;
    }
  }

  if (slot < 0) {
    if (lastMissedDiv != div) {
      cacheMissCount++;
      lastMissedDiv = div;
    }

    requestBlockLocked(blockStartFor(div));
    xSemaphoreGive(cacheMutex);
    return; // No LittleFS read on the time-critical display core!
  }

  lastMissedDiv = -1;
  activeCache = slot;

  const CacheBlock &block = cacheBlocks[slot];
  size_t localBase = (size_t)(div - block.start) * SLICE_SIZE;

  // ------------------------------------------------
  // STEP 3: Copy colors directly to DotStar RAM
  // ------------------------------------------------

  // Keep mutex locked while copying cache data
  for (int s = 0; s < 2; s++) {

    // Locate this strip's data within the cached division
    const uint8_t *src =
        block.data + localBase + s * STRIP_SIZE;

    // Get the destination pixel buffer
    uint8_t *dst = strips[s]->getPixels();

    if (!dst) {
      xSemaphoreGive(cacheMutex);
      return;
    }

    // Copy RGB into BGR format
    for (int i = 0; i < NUM_LEDS; i++) {
      //The confusing notation for indexing is done for speed.
      dst[i * 3 + 0] = src[i * 3 + 2]; // B
      dst[i * 3 + 1] = src[i * 3 + 1]; // G
      dst[i * 3 + 2] = src[i * 3 + 0]; // R
    }
  }

  // Now that we are displaying this block, preload the prior block.
  requestBlockLocked(previousBlockStart(block.start));
  xSemaphoreGive(cacheMutex);
//These variables are only relevant to statistics
  static uint32_t lastPrint = 0;
  static uint32_t showCount = 0;
  static uint32_t totalShowTime[2] = {0, 0};
  static uint32_t maxShowTime[2] = {0, 0};
  static uint32_t divisionCount = 0;
  static uint32_t totalDivisionTime = 0;

  uint32_t t0 = micros();
  stripa.show(); // ONCE per strip
  uint32_t aTime = micros() - t0;

  t0 = micros();
  stripb.show();
  uint32_t bTime = micros() - t0;

  showCount++;
  totalShowTime[0] += aTime;
  totalShowTime[1] += bTime;

  if (aTime > maxShowTime[0]) maxShowTime[0] = aTime;
  if (bTime > maxShowTime[1]) maxShowTime[1] = bTime;

  lastDisplayedDiv = div;
  divisionCount++;
  totalDivisionTime += micros() - divisionStart;


//This is the statistics output, this can be an extremely useful tool for debugging current and future problems with the display. 
  if (false) {
    lastPrint = millis();

    uint32_t loads, loadTime, loadMax, errors, misses;

    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    loads = cacheLoadCount; cacheLoadCount = 0;
    loadTime = cacheLoadTotalUs; cacheLoadTotalUs = 0;
    loadMax = cacheLoadMaxUs; cacheLoadMaxUs = 0;
    errors = cacheLoadErrors; cacheLoadErrors = 0;
    misses = cacheMissCount; cacheMissCount = 0;
    xSemaphoreGive(cacheMutex);

    Serial.printf("Strip 0: %lu/s | Avg: %lu us | Max: %lu us\n",
                  (unsigned long)showCount,
                  (unsigned long)(totalShowTime[0] / showCount),
                  (unsigned long)maxShowTime[0]);

    Serial.printf("Strip 1: %lu/s | Avg: %lu us | Max: %lu us\n",
                  (unsigned long)showCount,
                  (unsigned long)(totalShowTime[1] / showCount),
                  (unsigned long)maxShowTime[1]);

    Serial.printf("Divisions/sec: %lu | Avg display path: %lu us\n",
                  (unsigned long)divisionCount,
                  (unsigned long)(totalDivisionTime / divisionCount));

    Serial.printf("Async cache loads: %lu | Avg: %lu us | Max: %lu us\n",
                  (unsigned long)loads,
                  (unsigned long)(loads ? loadTime / loads : 0),
                  (unsigned long)loadMax);

    Serial.printf("Unique cache misses: %lu | Read errors: %lu\n\n",
                  (unsigned long)misses, (unsigned long)errors);

    showCount = 0;
    totalShowTime[0] = totalShowTime[1] = 0;
    maxShowTime[0] = maxShowTime[1] = 0;
    divisionCount = 0;
    totalDivisionTime = 0;
  }
}

// ================= DISPLAY CONTROLLER =================

void updateDisplay() {

  if (!imageFile) {
    return;
  }
  

  uint32_t pulse;
  uint32_t period;

  noInterrupts();
  pulse = last_pulse_us;
  period = period_us;
  interrupts();

  if (pulse == 0 || period == 0) {
    return;
  }

  uint32_t now = micros();
  uint32_t elapsed = (now - pulse) % period;

  uint32_t div = (uint64_t)elapsed * DIVISIONS / period;
  div = (DIVISIONS - 1 - div) % DIVISIONS;

  div = (div + (uint32_t)(
    (ANGLE_OFFSET_DEG / 360.0f) * DIVISIONS
  )) % DIVISIONS;

  displayDivision(div);
}


// ================= SETUP =================

void setup() {

  Serial.begin(115200);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);


  // Initialize acknowledgement pin
  pinMode(ACK_PIN, OUTPUT);
  digitalWrite(ACK_PIN, LOW);

  // Initialize UART
  Serial2.setRxBufferSize(65536);
  Serial2.begin(1000000, SERIAL_8N1, 16, 17);

  // Initialize LittleFS
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed");
    while (1);
  }

  Serial.println("LittleFS mounted");

#if FORMAT_LITTLEFS_ON_BOOT
  // WARNING: Erases ALL files in the LittleFS partition on every startup.
  if (!LittleFS.format()) {
    Serial.println("LittleFS format failed");
    while (1);
  }
  Serial.println("LittleFS formatted: all stored images erased");
#endif

  Serial.printf("LittleFS total: %u bytes, free: %u bytes\n",(unsigned int)LittleFS.totalBytes(),(unsigned int)(LittleFS.totalBytes() - LittleFS.usedBytes()));

  // Initialize LED strips
  vspi.begin(18, -1, 23, -1);
  hspi.begin(14, -1, 13, -1);
  stripa.begin();
  stripb.begin();

  stripa.setBrightness(50);
  stripb.setBrightness(50);

  stripa.show();
  stripb.show();

  // Initialize Hall sensor
  pinMode(HALL_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);

  attachInterrupt(
    digitalPinToInterrupt(HALL_PIN),
    hallISR,
    FALLING
  );


  // Set up the cache reader on the other CPU core (Core 0).
  cacheMutex = xSemaphoreCreateMutex();
  if (!cacheMutex) {
    Serial.println("Failed to create cache mutex");
    while (1) delay(100);
  }
  if (xTaskCreatePinnedToCore(cacheReaderTask, "cacheReader", 4096, nullptr, 1, &cacheTaskHandle, 0) != pdPASS) {
    Serial.println("Failed to start cache reader task");
    while (1) delay(100);
  }

  // Load existing image, then enable background prefetched reads.
  openImage();
  resumeCacheReader();

  Serial.printf("Board %d configured for physical blades %d and %d\n",BOARD_ID, inda, indb);
  Serial.println("System ready");
}


// ================= MAIN LOOP =================

void loop() {
  
  

  // Check for new image
  if (Serial2.available() >= 5) { // 4-byte size + 1-byte target board ID
    pauseCacheReader();  // Close background LittleFS reader before upload
    receiveImage();
    resumeCacheReader(); // Reset/prefetch blocks from the new or old image
    return;
  }
  

  // Display image normally
  updateDisplay();
}
