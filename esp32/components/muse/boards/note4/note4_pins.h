/*
 * ZecTrix NOTE4 Devkit (Monochrome 4.2" 400x300 SSD2683, PCB v1.0) Pin Map
 *
 * WARNING: Hardware targets ONLY the monochrome ZecTrix NOTE4 Devkit (PCB 1.0).
 * NEVER flash onto the four-color NOTE4C (different panel lut/bpp framing).
 *
 * Hardware pin definitions derived from Zectrix Lab's MIT-licensed
 * zectrix-note4-epd-demo reference repository.
 */
#ifndef NOTE4_PINS_H_
#define NOTE4_PINS_H_

#if defined(CONFIG_MUSE_BOARD_ZECTRIX_NOTE4C) || defined(ZECTRIX_TARGET_NOTE4C)
#error "This firmware targets ONLY the monochrome ZecTrix NOTE4 (PCB 1.0), NOT NOTE4C."
#endif

#include "driver/gpio.h"

/* SSD2683 4.2-inch 400x300 B/W E-Paper Display (SPI3) */
#define NOTE4_EPD_WIDTH             400
#define NOTE4_EPD_HEIGHT            300
#define NOTE4_EPD_1BPP_BYTES        ((NOTE4_EPD_WIDTH * NOTE4_EPD_HEIGHT) / 8) /* 15000 */
#define NOTE4_EPD_4BPP_BYTES        ((NOTE4_EPD_WIDTH * NOTE4_EPD_HEIGHT) / 2) /* 60000 */

#define NOTE4_EPD_SPI_HOST          SPI3_HOST
#define NOTE4_EPD_SPI_HZ            (20 * 1000 * 1000)
#define NOTE4_EPD_PIN_POWER         GPIO_NUM_6
#define NOTE4_EPD_PIN_BUSY          GPIO_NUM_8   /* Active LOW while SSD2683 is busy */
#define NOTE4_EPD_PIN_RST           GPIO_NUM_9
#define NOTE4_EPD_PIN_DC            GPIO_NUM_10
#define NOTE4_EPD_PIN_CS            GPIO_NUM_11
#define NOTE4_EPD_PIN_SCLK          GPIO_NUM_12
#define NOTE4_EPD_PIN_MOSI          GPIO_NUM_13

/* Physical Buttons (all active LOW, internal pull-up enabled) */
#define NOTE4_PIN_BTN_OK            GPIO_NUM_0   /* Front circular BOOT / Confirm / Talk */
#define NOTE4_PIN_BTN_UP            GPIO_NUM_39  /* Right-side upper key */
#define NOTE4_PIN_BTN_DOWN          GPIO_NUM_18  /* Right-side lower key / 3s power-off */

/* Power Latch, Status LED, Battery ADC & Charger Status */
#define NOTE4_PIN_VBAT_LATCH        GPIO_NUM_17  /* HIGH keeps battery power rail latched */
#define NOTE4_PIN_POWER_LED         GPIO_NUM_3   /* Active LOW green status LED */
#define NOTE4_PIN_BAT_ADC           GPIO_NUM_4   /* ADC1_CH3 via 2x resistor divider */
#define NOTE4_BAT_ADC_UNIT          ADC_UNIT_1
#define NOTE4_BAT_ADC_CHANNEL       ADC_CHANNEL_3
#define NOTE4_PIN_CHG_DETECT        GPIO_NUM_2   /* CHRG_L: 0 = charging */
#define NOTE4_PIN_CHG_FULL          GPIO_NUM_1   /* STDBY_H: 1 = charge complete */

/* Shared Peripheral I2C Bus (ES8311, PCF8563 RTC, NT3H2111 NFC) */
#define NOTE4_PIN_I2C_SDA           GPIO_NUM_47
#define NOTE4_PIN_I2C_SCL           GPIO_NUM_48
#define NOTE4_I2C_PORT              I2C_NUM_0
#define NOTE4_I2C_HZ                400000

#define NOTE4_RTC_PCF8563_ADDR      0x51         /* 7-bit I2C address */
#define NOTE4_PIN_RTC_INT           GPIO_NUM_5

#define NOTE4_NFC_NT3H_ADDR         0x55         /* 7-bit I2C address */
#define NOTE4_PIN_NFC_FD            GPIO_NUM_7   /* Active LOW field detect */
#define NOTE4_PIN_NFC_POWER         GPIO_NUM_21  /* Active HIGH NFC rail enable */

/* ES8311 Audio Codec & Speaker PA (Full-duplex I2S0 @ 16 kHz) */
#define NOTE4_AUDIO_SAMPLE_RATE     16000
#define NOTE4_PIN_AUDIO_POWER       GPIO_NUM_42  /* Active HIGH codec power rail */
#define NOTE4_PIN_AUDIO_PA          GPIO_NUM_46  /* Active HIGH speaker amplifier */
#define NOTE4_PIN_I2S_MCLK          GPIO_NUM_14
#define NOTE4_PIN_I2S_BCLK          GPIO_NUM_15
#define NOTE4_PIN_I2S_DIN           GPIO_NUM_16  /* Codec DOUT -> ESP32 RX (Mic) */
#define NOTE4_PIN_I2S_WS            GPIO_NUM_38
#define NOTE4_PIN_I2S_DOUT          GPIO_NUM_45  /* ESP32 TX -> Codec DIN (Speaker) */

#endif  /* NOTE4_PINS_H_ */
