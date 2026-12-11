# Hardware: parts and wiring

Two boards. The edge node runs on a power bank. The base station runs from USB, and the same
cable carries its serial log to the PC.

## Parts list

| Board | Part | Notes |
|---|---|---|
| Edge node | ELEGOO Arduino Uno R3 (ATmega328P, 5 V) | |
| | Sensirion SGP41 VOC/NOx sensor breakout (I²C 0x59) | Deployed sensor. The bare SGP41 is 1.7–3.6 V, so use a breakout with a regulator and level shifting when you run it from 5 V |
| | MQ-135 gas sensor module (Flying Fish / MH, AO + DO) + 2N2222 + 1 kΩ | Earlier sensor (see [history.md](history.md)). The transistor switches the heater from D7 |
| | Adafruit RFM95W LoRa breakout, 915 MHz, with antenna | |
| | 10,000 mAh 5 V USB power bank | Replaced a 9 V battery, which only lasted about 6–9 h |
| Base station | ESP32 Dev Module (CP2102 USB) | Lab kit board |
| | Adafruit RFM95W LoRa breakout, 915 MHz, with antenna | |
| | Red / yellow / green LEDs + resistors | State display |
| | SONGLE SRD-05VDC-SL-C 5 V relay, driven by a 2N2222 + 1 kΩ from D12 | Switches the vent fan |
| | 3–6 V DC mini motor with fan blade | The "vent" |
| | 470 µF 16 V capacitor on the 5 V rail | Buffers the relay/fan inrush |
| | Potentiometer on D34, push buttons on D32 / D33 | Pot + Button 1: demo signal injection. Button 2: physical presence for re-keying |
| | ATECC608A (I²C 0x60) | Lab kit chip. Read-only use; not provisioned, so log signing uses a software key (see [security.md](security.md)) |
| Not used | Passive buzzer (D27), 128×64 SPI OLED, BMP280, MPU-6050, servo | On the lab board but not driven by the firmware. The OLED's CS (D5) is held high because it shares the SPI bus |

## Edge node (Uno R3) wiring

Power: power bank → Uno USB-B. The Uno's 5 V and GND pins feed the breadboard rails.

### SGP41 (deployed sensor, env `sgp`)

| SGP41 breakout | Uno |
|---|---|
| SDA | A4 |
| SCL | A5 |
| VIN / GND | 5 V / GND rail (through the breakout's regulator) |

### RFM95W (SPI)

| RFM95W | Uno |
|---|---|
| VIN | 5 V rail |
| GND | GND rail |
| SCK | D13 |
| MISO | D12 |
| MOSI | D11 |
| CS | D10 |
| RST | D9 |
| G0 (DIO0 / IRQ) | D2 |

### MQ-135 (earlier sensor, envs `slice` / `regular` / `warmup` / `powerbank`)

Low-side heater switch: the module's GND goes through a 2N2222, so firmware can turn the
heater off between readings.

| From | To |
|---|---|
| MQ-135 VCC | 5 V rail |
| MQ-135 AO | A0 |
| MQ-135 DO | not connected |
| MQ-135 GND | 2N2222 collector (right pin, flat face toward you) |
| 2N2222 base (middle) | 1 kΩ → D7 (HIGH = heater on) |
| 2N2222 emitter (left) | GND rail |

With the heater off, the module's GND floats and A0 reads 1023. Only trust A0 after the heater
has warmed up.

## Base station (ESP32 Dev Module) wiring

| Function | ESP32 pin(s) |
|---|---|
| LED red / yellow / green | D2 / D4 / D15 |
| Fan relay driver (2N2222 base via 1 kΩ) | D12 (HIGH = fan on) |
| LoRa RFM95W: SCK · MOSI · MISO · CS · RST · G0 | D18 · D23 · D19 · D14 · D26 · D25 |
| OLED (unused, CS held high): SCK · MOSI · CS · DC · RES | D18 · D23 · D5 · D16 · D17 |
| Button 1 (demo: toggle pot injection) | D32, active low |
| Button 2 (hold at boot to re-key) | D33, active low |
| Potentiometer wiper (demo signal injection) | D34 |
| I²C SDA · SCL (ATECC608A 0x60) | D21 · D22 |
| Buzzer (unused) | D27 |

The base station polls the LoRa G0 pin from `loop()` and does not attach an interrupt.
RadioHead's interrupt handler did SPI work inside the ISR, which crashed the ESP32 during the
5 s alert bursts (see [history.md](history.md)).

## Safe testing

Test only with isopropyl alcohol vapour (a swab held near the sensor) and with potentiometer
signal injection on the `demo` base-station build. No open flames or smoke.
