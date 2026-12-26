/**
 * @file board_lilygo_t_embed_cc1101.h
 * Board definition: LilyGo T-Embed CC1101 / CC1101 Plus
 *
 * MCU:      ESP32-S3 (dual-core Xtensa LX7, 16 MB flash, 8 MB octal PSRAM)
 * Display:  ST7789 320x170 RGB565 via SPI2
 * Input:    Rotary Encoder (A/B/Button) + Key button
 * SubGHz:   CC1101 via SPI2 (shared bus with LCD + SD)
 * NRF24:    On-board NRF24L01 on the same SPI2 bus, separate CS/CE
 * NFC:      PN532 via I2C
 * SD Card:  SPI2 (shared bus with LCD + CC1101)
 * IR:       TX (IO02) + RX (IO01)
 * Speaker:  I2S DAC (IO46/IO40/IO07)
 * RGB LED:  WS2812 x8 (IO14)
 * Mic:      I2S PDM (IO42/IO39)
 */

#pragma once

/* ---- Board metadata ---- */
#define BOARD_NAME        "LilyGo T-Embed CC1101"
#define BOARD_TARGET      "esp32s3"

/* ---- Memory policy (see furi_hal_memory.h) ----
 * 8 MB octal PSRAM: large buffers and service data live there, while the
 * internal-SRAM budget is kept modest for DMA/ISR work and radio controllers. */
#define BOARD_HAS_PSRAM             1
#define BOARD_PSRAM_MODE_OCTAL      1
#define BOARD_PSRAM_SIZE_BYTES      (8U * 1024U * 1024U)
#define BOARD_SRAM_BUDGET_BYTES     (96U * 1024U)
#define BOARD_SRAM_FLOOR_BYTES      (16U * 1024U)

/* ---- Hardware Button / Encoder Pins ---- */
#define BOARD_PIN_BUTTON_BOOT   0   /* Encoder button (BOOT/IO00, active low) */
#define BOARD_PIN_BUTTON_KEY    6   /* Side key button */
#define BOARD_PIN_BATTERY_ADC   UINT16_MAX  /* No battery ADC; BQ27220 fuel gauge */

/* ---- Rotary Encoder ---- */
#define BOARD_PIN_ENCODER_A     4
#define BOARD_PIN_ENCODER_B     5
#define BOARD_PIN_ENCODER_BTN   0   /* Same as BOOT button */

/* The T-Embed has one rotary axis: plain rotation emits Up/Down and
 * OK+rotation emits Left/Right. Views that handle both axes themselves
 * (text/byte input, archive, selection screens) read those events raw. */
#define BOARD_INPUT_DPAD        0

/* ---- LCD Pins (ST7789 via SPI2) ---- */
#define BOARD_PIN_LCD_MOSI      9
#define BOARD_PIN_LCD_SCLK      11
#define BOARD_PIN_LCD_SPI_MISO  10  /* Shared with SD_MISO / CC1101 MISO */
#define BOARD_PIN_LCD_DC        16
#define BOARD_PIN_LCD_CS        41
#define BOARD_PIN_LCD_RST       UINT16_MAX  /* No LCD reset GPIO; RESX tied to chip reset (GPIO40 is speaker WCLK) */
#define BOARD_PIN_LCD_BL        21  /* Backlight PWM */

/* ---- LCD Display Configuration ---- */
#define BOARD_LCD_H_RES         320     /* Native width after swap_xy */
#define BOARD_LCD_V_RES         170     /* Native height after swap_xy */
#define BOARD_LCD_SPI_HOST      SPI2_HOST
/* 320x170 has 1.68x the pixels of Cardputer's 240x135 panel. At 40 MHz a full
 * RGB565 frame takes ~22 ms on the wire, longer than the panel's ~16.7 ms
 * scanout, so every update tears across scanlines and reads as flicker.
 * 80 MHz brings the transfer down to ~11 ms, matching Cardputer's refresh. */
#define BOARD_LCD_SPI_FREQ_HZ   (80 * 1000 * 1000)
#define BOARD_LCD_CMD_BITS      8
#define BOARD_LCD_PARAM_BITS    8
#define BOARD_LCD_SWAP_XY       true
#define BOARD_LCD_MIRROR_X      false   /* 180° rotated vs Waveshare */
#define BOARD_LCD_MIRROR_Y      true    /* 180° rotated vs Waveshare */
#define BOARD_LCD_INVERT_COLOR  true    /* T-Embed ST7789 uses display inversion ON */
#define BOARD_LCD_GAP_X         0       /* Hardware-verified panel offset */
#define BOARD_LCD_GAP_Y         35      /* Hardware-verified panel offset */
#define BOARD_LCD_BL_ACTIVE_LOW false   /* Backlight is active-high */
/* T-Embed drives the backlight LED directly from GPIO21. The shared 256 Hz
 * timer is visible as flicker on this panel; run PWM above the eye's flicker
 * fusion range while keeping the same 8-bit duty scale. */
#define BOARD_LCD_BACKLIGHT_PWM_FREQ_HZ 20000
#define BOARD_LCD_COLOR_ORDER_BGR false /* RGB order with esp_lcd driver */
#define BOARD_LCD_SIDE_MARGIN   0       /* Use the full 320x170 panel width */
/* T-Embed is a transmissive TFT: going to duty 0 reads as a dead black screen.
 * Keep a low idle floor (~15% duty) so the timeout visibly dims the display and
 * any wheel/key input wakes it back to the user's saved brightness. Deep sleep
 * and shutdown still cut the pin fully through furi_hal_power.c. */
#define BOARD_LCD_BACKLIGHT_MIN 24

/* Flipper framebuffer → display color mapping (RGB565, native byte order) */
#define BOARD_LCD_FG_COLOR      0xA0FD  /* Flipper Orange 0xFDA0 byte-swapped for S3 SPI */
#define BOARD_LCD_FG_COLOR_RB   0x5F03  /* Same orange with R/B swapped — for post-flash BGR state */
#define BOARD_LCD_BG_COLOR      0x0000  /* Black */

/* ---- SD Card Pins (shared SPI2 bus with LCD and CC1101) ---- */
#define BOARD_HAS_SD            1
#define BOARD_PIN_SD_CS         13
#define BOARD_PIN_SD_MOSI       9
#define BOARD_PIN_SD_MISO       10
#define BOARD_PIN_SD_SCLK       11

/* ---- Touch Controller — NOT PRESENT (rotary encoder input) ---- */
#define BOARD_PIN_TOUCH_SCL     UINT16_MAX
#define BOARD_PIN_TOUCH_SDA     UINT16_MAX
#define BOARD_PIN_TOUCH_RST     UINT16_MAX
#define BOARD_PIN_TOUCH_INT     UINT16_MAX
#define BOARD_TOUCH_I2C_ADDR    0x00
#define BOARD_TOUCH_I2C_PORT    I2C_NUM_0
#define BOARD_TOUCH_I2C_FREQ_HZ 0
#define BOARD_TOUCH_I2C_TIMEOUT 0

/* ---- SubGHz / CC1101 (shared SPI2 bus with LCD + SD) ---- */
#define BOARD_PIN_CC1101_SCK    11      /* Shared with LCD_CLK and SD_SCLK */
#define BOARD_PIN_CC1101_CSN    12      /* LORA_CS */
#define BOARD_PIN_CC1101_MISO   10      /* Shared with SD_MISO */
#define BOARD_PIN_CC1101_MOSI   9       /* Shared with LCD_MOSI and SD_MOSI */
#define BOARD_PIN_CC1101_GDO0   3       /* LORA_IO0 — CC1101 GDO0 interrupt */
#define BOARD_PIN_CC1101_GDO2   38      /* LORA_IO2 — CC1101 GDO2 */
#define BOARD_PIN_CC1101_SW1    47      /* RF band switch: see table below */
#define BOARD_PIN_CC1101_SW0    48      /* RF band switch: see table below */
/* Band selection: SW1=H SW0=L → 315MHz, SW1=L SW0=H → 868/915MHz, SW1=H SW0=H → 434MHz */
#define BOARD_CC1101_SPI_SHARED 1       /* CC1101 shares SPI2_HOST with LCD+SD (CS-muxed) */

/* ---- NRF24L01 (built-in, parallel to CC1101 on the shared SPI bus) ---- */
/* The T-Embed CC1101 board carries an on-board NRF24L01 that sits on the same
 * SPI2_HOST as LCD+SD+CC1101 but with its own CS and CE pins. IRQ is not wired. */
#define BOARD_PIN_NRF24_SCK     BOARD_PIN_CC1101_SCK    /* IO11 -- shared */
#define BOARD_PIN_NRF24_MISO    BOARD_PIN_CC1101_MISO   /* IO10 -- shared */
#define BOARD_PIN_NRF24_MOSI    BOARD_PIN_CC1101_MOSI   /* IO9  -- shared */
#define BOARD_PIN_NRF24_CSN     44                      /* IO44 -- NRF24-only */
#define BOARD_PIN_NRF24_CE      43                      /* IO43 -- NRF24-only */
#define BOARD_HAS_NRF24         1

/* ---- Power Enable (controls CC1101 + WS2812 power) ---- */
#define BOARD_PIN_PWR_EN        15      /* Must be HIGH to power CC1101 and WS2812 */

/* Idle deep sleep: after two minutes without an input event the T-Embed powers
 * down into ESP32-S3 deep sleep. The OK/BOOT encoder button (BOARD_PIN_BUTTON_BOOT,
 * GPIO0 active low) is the only wake source, so rotary turns and the side key do
 * not wake the device. The timeout is user-adjustable (including OFF) in
 * Settings -> Power -> Auto PowerOff once the new settings version is saved. */
#define BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS 120000U
#define BOARD_AUTO_POWEROFF_IN_APPS          1

/* ---- IR ---- */
#define BOARD_PIN_IR_TX         2       /* IR_EN */
#define BOARD_PIN_IR_RX         1       /* IR_RX */

/* ---- NFC / PN532 (via I2C) ---- */
#define BOARD_PIN_NFC_SCL       18
#define BOARD_PIN_NFC_SDA       8
#define BOARD_PIN_NFC_IRQ       17
#define BOARD_PIN_NFC_RST       45      /* PN532_RF_RES */
#define BOARD_NFC_I2C_PORT      I2C_NUM_0
#define BOARD_NFC_I2C_ADDR      0x24

/* ---- Speaker (I2S) ---- */
#define BOARD_PIN_SPEAKER_BCLK  46
#define BOARD_PIN_SPEAKER_WCLK  40
#define BOARD_PIN_SPEAKER_DOUT  7

/* ---- WS2812 RGB LED Strip ---- */
#define BOARD_PIN_WS2812_DATA   14
#define BOARD_WS2812_LED_COUNT  8

/* ---- Microphone (I2S PDM) ---- */
#define BOARD_PIN_MIC_DATA      42
#define BOARD_PIN_MIC_CLK       39
#define BOARD_MIC_PDM           1

/* ---- Qwiic / External I2C (shared with NFC) ---- */
#define BOARD_PIN_QWIIC_SDA     8       /* Shared with NFC SDA */
#define BOARD_PIN_QWIIC_SCL     18      /* Shared with NFC SCL */
#define I2C_SDA_GPIO            BOARD_PIN_QWIIC_SDA
#define I2C_SCL_GPIO            BOARD_PIN_QWIIC_SCL
#define BOARD_GPIO_SDA_NAME     "G8 (SDA)"
#define BOARD_GPIO_SCL_NAME     "G18 (SCL)"

/* ---- External NMEA GPS on header pins (optional, shared with NRF24) ----
 * IO43/IO44 are the board's NRF24 CE/CSN pins. The same pins can be configured
 * as UART1 TX/RX at 9600 baud for an external GPS receiver while Wardriving is
 * active. Only one function can own the pins at a time: furi_hal_gps_init()
 * claims them as UART and furi_hal_gps_deinit() (or a failed probe) parks them
 * as inputs so the NRF24 driver can reclaim them through its normal init.
 * The built-in NRF24 remains the default peripheral when GPS is not in use. */
#define BOARD_HAS_GPS                 1
#define BOARD_GPS_SHARED_UART_PINS    1
#define BOARD_PIN_GPS_UART            1
#define BOARD_PIN_GPS_TX              43
#define BOARD_PIN_GPS_RX              44
#define BOARD_PIN_GPS_BAUD            9600

/* ---- Features ---- */
#define BOARD_HAS_TOUCH         0
#define BOARD_HAS_ENCODER       1
#define BOARD_HAS_SD_CARD       1
#define BOARD_HAS_BLE           1
#define BOARD_HAS_RGB_LED       1
/* The WS2812 ring is reserved for the user's ambient LED settings (colour,
 * brightness, effect, timeout). App/charging state indication is disabled on
 * this board so notification sequences and legacy channel writes stay silent. */
#define BOARD_LED_USER_ONLY     1
#define BOARD_HAS_VIBRO         0
#define BOARD_HAS_SPEAKER       1
#define BOARD_HAS_IR            1
#define BOARD_HAS_IR_TX         1
#define BOARD_HAS_IR_RX         1
#define BOARD_HAS_IBUTTON       0
#define BOARD_HAS_RFID          0       /* No 125 kHz RFID front-end (IO43/44 are NRF24 CE/CSN) */
#define BOARD_HAS_NFC           1
#define BOARD_HAS_SUBGHZ        1       /* Built-in CC1101 */
#define BOARD_HAS_MIC           1
#define BOARD_HAS_ES8311        0       /* PDM microphone; no I2C audio codec */
#define BOARD_HAS_IMU           0
#define FURI_HAL_SPEAKER_GPIO   BOARD_PIN_SPEAKER_DOUT

/* ---- RFID / RDM6300 — not fitted; IO43/44 are NRF24 CE/CSN ---- */
#define BOARD_PIN_RFID_RX       UINT16_MAX
#define BOARD_PIN_RFID_TX       UINT16_MAX
#define BOARD_RFID_UART_NUM     1       /* UART1 */

/* Battery Charger / Fuel gauge (shared Qwiic I2C bus) */
#define BQ27220_ADDR            0x55
#define BQ_I2C_PORT             I2C_NUM_0
#define BQ_I2C_SDA              BOARD_PIN_QWIIC_SDA
#define BQ_I2C_SCL              BOARD_PIN_QWIIC_SCL
#define HIGH_DRAIN_CURRENT_THRESHOLD (-200)
#define FURI_HAL_POWER_VIRTUAL_CAPACITY_MAH     (1300U)
#define BQ25896_CHARGE_LIMIT    1280
