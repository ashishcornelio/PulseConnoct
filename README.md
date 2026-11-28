# PulseConnect – Connections

This document covers only the wiring for the accelerometer and display, and the ESP32 access point connection.

## I2C Bus (shared)

The accelerometer and display share one I2C bus on the ESP32.

| Signal | ESP32 GPIO |
|--------|-----------|
| SDA    | GPIO 21   |
| SCL    | GPIO 22   |

The bus runs at 100 kHz.

## Accelerometer (MPU6050)

| MPU6050 Pin | Connects to        |
|-------------|--------------------|
| VCC         | 3.3 V              |
| GND         | GND                |
| SDA         | ESP32 GPIO 21      |
| SCL         | ESP32 GPIO 22      |
| AD0         | 3.3 V (see note)   |

**I2C address: `0x69`**. The firmware initialises the sensor at `0x69`, so the **AD0 pin must be pulled HIGH (3.3 V)**. If AD0 is left low/grounded, the address is `0x68` and the sensor will not be detected.

## Display (SSD1306 OLED, 128×64)

| OLED Pin | Connects to   |
|----------|---------------|
| VCC      | 3.3 V         |
| GND      | GND           |
| SDA      | ESP32 GPIO 21 |
| SCL      | ESP32 GPIO 22 |

**I2C address: `0x3C`**. No reset pin is used.

## Access Point Connection

Once movement is detected, the ESP32 starts its own Wi-Fi access point (running alongside any station connection).

| Setting      | Value                            |
|--------------|----------------------------------|
| SSID         | `PulseConnect-WB001`             |
| Password     | `pulse1234`                      |
| IP address   | `192.168.4.1` (ESP32 default)    |
| Web server   | Port `80`                        |

**To connect:**

1. Power the device and move it to wake it from standby (the AP is off while in standby).
2. On your phone or laptop, join the Wi-Fi network `PulseConnect-WB001` using the password above.
3. Open `http://192.168.4.1/` in a browser to view the live heart rate, SpO2 and fall status page.

**Available AP endpoints:**

| Endpoint  | Method | Description                          |
|-----------|--------|--------------------------------------|
| `/`       | GET    | Live status web page                 |
| `/status` | GET    | Current readings as JSON             |
