#pragma once

// =============================================================================
// Attaky Mesh (Core + a LoRa expansion module + bottom keyboard) pin definitions
//
// Differences from the T-Deck that matter beyond pin numbers:
//   * The display has its own SPI bus; the modem keeps the shared one.
//   * The keyboard is a dual-AW9523 5x5 matrix scanned by the host.
//   * Touch is an FT6636 whose reset line sits behind an AW9523 expander.
//   * There is no trackball; the Core D-pad and touch navigate instead.
//   * There is no audio codec and no switched peripheral rail.
//   * USB-C is a UART bridge into UART0, so Serial is not native USB CDC.
//
// One build serves both LoRa expansion module families; hal/LoraModule.h
// identifies the fitted one at start-up:
//   standard = crystal-clocked SX1262 module whose RF switch runs off DIO2.
//   Pager    = LoRa Pager and LoRa Pager 1W: TCXO-clocked SX1262 module, DIO2
//              on the transmit side of the RF switch and RXEN driven by the
//              host; adds a microSD slot on the modem bus, a passive buzzer
//              and a vibration motor.
// =============================================================================

// --- Board Identity / Branding ---
#define BOARD_COMPONENT_ID "attaky"
#define BOARD_BOOT_NAMESPACE "attaky"
#define DEVICE_NAME              "Attaky"
#define DEVICE_AP_PREFIX         "attaky"
#define BOARD_CONFIRM_INPUT_NAME "OK"
#define BOARD_DEFAULT_BRIGHTNESS 100

#include "config/FirmwareVersion.h"
#define BOARD_RELEASE_REPO    "ratspeak/ratspeak-handheld"
#define HAS_CONTACT_RENAME    true

// --- Feature Flags ---
#define HAS_DISPLAY     true
#define HAS_KEYBOARD    true
#define HAS_TOUCH       true
#define HAS_TRACKBALL   false
#define HAS_SCROLLWHEEL false
#define HAS_DPAD        true
#define HAS_LORA        true
#define HAS_WIFI        true
#define HAS_SD          true    // Pager modules only
#define HAS_AUDIO       true    // buzzer alerts, Pager modules only
#define HAS_GPS         true
// The battery comes from a fuel gauge or current monitor, not a tunable ADC model.
#define HAS_BATTERY_MODEL false
#define HAS_RNODE_MODE  false

// --- Persisted Names (never rename once shipped: user data depends on them) ---
#define NVS_NS_IDENTITY      "attaky_id"
#define NVS_NS_MSG           "attaky_msg"
#define SD_PATH_ROOT         "/attaky"
#define SD_PATH_CONFIG_DIR   "/attaky/config"
#define SD_PATH_USER_CONFIG  "/attaky/config/user.json"
#define SD_PATH_MESSAGES     "/attaky/messages"
#define SD_PATH_CONTACTS     "/attaky/contacts"
#define SD_PATH_IDENTITY_DIR "/attaky/identity"
#define SD_PATH_IDENTITY     "/attaky/identity/identity.key"
#define SD_PATH_IMPORT_IDENTITY "/attaky/identity/import.identity"
#define SD_PATH_IMPORT_ID    "/attaky/identity/import.key"
#define SD_PATH_TRANSPORT    "/attaky/transport"

// --- SX1262 LoRa Radio (own SPI bus) ---
#define LORA_CS              8
#define LORA_IRQ            21   // DIO1
#define LORA_RST             9
#define LORA_BUSY           16
#define LORA_TXEN           -1   // DIO2 drives the transmit side on every module

// --- SX1262 Radio Configuration ---
// The radio object starts with the standard module's settings: a 32 MHz
// crystal and no host-driven RF switch pin. TCXO control on that module makes
// the modem wait for an oscillator that is not there, so it stays off unless
// a Pager module has been identified.
#define LORA_RXEN               -1
#define LORA_HAS_TCXO           false
// Pager modules carry a 32 MHz TCXO supplied from DIO3 at 1.8 V; without it
// the modem has no reference clock. Their RXEN is high to receive and low to
// transmit.
#define LORA_TCXO_VOLTAGE       0x02   // MODE_TCXO_1_8V_6X, used only with a TCXO
#define LORA_PAGER_RXEN         15
#define LORA_DIO2_AS_RF_SWITCH  true
#define LORA_USE_DCDC_REGULATOR false
#define LORA_OCP_TUNED          0x38
#define LORA_DEFAULT_FREQ       915000000
#define LORA_DEFAULT_BW         250000   // Medium Fast preset
#define LORA_DEFAULT_SF         9
#define LORA_DEFAULT_CR         5
// Output tracks the request to about 17 dBm and compresses above it.
#define LORA_DEFAULT_TX_POWER   17
#define LORA_DEFAULT_PREAMBLE   18

// --- Modem SPI bus (the display has its own, below) ---
#define SPI_SCK              5
#define SPI_MISO             7
#define SPI_MOSI             6

// --- Display (ST7789 240x320, dedicated SPI bus) ---
#define TFT_CS              45
#define TFT_DC              12
#define TFT_RST             10
#define TFT_BL              14
#define TFT_WIDTH           320
#define TFT_HEIGHT          240
#define TFT_SPI_FREQ        40000000
#define TFT_SPI_HOST        SPI3_HOST
#define TFT_SCK             11
#define TFT_MOSI            13
#define TFT_MISO            -1   // the panel has no read-back line
// The panel sits 180 degrees rotated from the controller in this enclosure, so
// landscape is rotation 3. The touch mapping in Ft6636Touch.cpp is derived
// from this value; changing one without the other makes every tap miss.
#define TFT_ROTATION        3
#define TFT_BL_INVERT       false
#define TFT_PWM_FREQ        12000

// --- I2C Bus (keyboard halves + touch + Core expander + battery gauge) ---
#define I2C_SDA              2
#define I2C_SCL              1
#define I2C_FREQUENCY   400000

// --- Keyboard (two AW9523 halves, 5x5 each) ---
#define KB_AW9523_ADDR_L    0x5A
#define KB_AW9523_ADDR_R    0x5B
// Every key, touch and sensor interrupt is aggregated onto this line.
#define KB_INT               4

// --- Core expander (D-pad, POWER key, touch reset) ---
#define CORE_AW9523_ADDR    0x59

// --- Touchscreen (FT6636 capacitive) ---
#define TOUCH_I2C_ADDR_1    0x38
#define TOUCH_I2C_ADDR_2    0x38
// Reset is behind the Core expander (active low), so it is not a host GPIO.
#define TOUCH_RESET_AW9523_P1BIT 3      // P1_3
#define TOUCH_INT           -1
// A new touch wakes a sleeping display, as the keys do.
#define TOUCH_WAKES_SCREEN   true

// --- SD Card (LoRa Pager modules: shares the modem SPI bus) ---
// The Pager modules pull this line up; on the standard module it is not
// connected. That difference is what identifies the module family.
#define SD_CS               39

// --- Alerts (LoRa Pager modules) ---
#define BUZZER_PIN          40   // passive buzzer, low-side driver
// The vibration motor driver input is on the Core expander (active high), not
// on a host GPIO. It is parked low on every module: the line floats until it
// is configured, and a floating line runs the motor.
#define VIBRATION_AW9523_P1BIT 4      // P1_4

// --- GPS (UART, 9600 8N1) ---
#define GPS_TX              18   // ESP TX -> GPS RX
#define GPS_RX              17   // GPS TX -> ESP RX
#define GPS_BAUD            9600

// --- Hardware Constants ---
#define MAX_PACKET_SIZE     255
#define SPI_FREQUENCY       8000000
