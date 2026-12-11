# Hardware: parts and wiring

Two boards. The edge node runs on a power bank. The base station runs from USB, and the same
cable carries its serial log to the PC.

## Bill of materials

One complete system (one edge node + one base station), as built for the 72 h test.

| Component | Qty | Board | Notes |
|---|---|---|---|
| Arduino Uno R3 (ELEGOO, ATmega328P, 5 V) | 1 | Edge | |
| Sensirion SGP41 VOC/NOx breakout (I²C 0x59) | 1 | Edge | Deployed sensor. The bare SGP41 is 1.7–3.6 V, so use a breakout with a regulator and level shifting when you run it from 5 V |
| RFM95W 915 MHz LoRa module (Adafruit breakout) + antenna | 2 | Edge + base | One per board |
| ESP32 Dev Module (CP2102 USB) | 1 | Base | Lab kit board |
| 10,000 mAh 5 V USB power bank | 1 | Edge | Replaced a 9 V battery, which only lasted about 6–9 h |
| 5 V relay (SONGLE SRD-05VDC-SL-C) + 2N2222 transistor + 1 kΩ resistor | 1 | Base | Relay driver on D12, switches the fan |
| 5 V fan (3–6 V DC mini motor with blade) | 1 | Base | The "vent" |
| Red, yellow, green LEDs + resistors | 3 | Base | State display |
| ATECC608A (on the lab board, not provisioned) | 1 | Base | Read-only use; log signing uses a software key until staff provision it (see [security.md](security.md)) |
| Breadboards, wires, USB cables, diode, 470 µF 16 V capacitor | as needed | Both | The capacitor buffers the relay/fan inrush on the 5 V rail |

Also on the lab board and used: a potentiometer on D34 and push buttons on D32 / D33 (Button 1 =
demo signal injection, Button 2 = physical presence for re-keying).

Earlier sensor, not in the deployed system: an MQ-135 module (Flying Fish / MH) + 2N2222 +
1 kΩ to switch its heater from D7 (see [ADR-003](architecture-decisions.md#adr-003-mq-135-with-a-duty-cycled-heater)).

On the lab board but not driven by the firmware: passive buzzer (D27), 128×64 SPI OLED, BMP280,
MPU-6050, servo. The OLED's CS (D5) is held high because it shares the SPI bus.

### Unit cost at volume

| Item | Cost |
|---|---|
| SGP41 | $11 |
| Microcontroller (a bare ATmega328P replaces the Uno at volume) | $1 |
| Battery | $25 |
| **Per edge node** | **$37** |
| **Per base station** (base kit cost) | **$20** |

The battery cost goes up or down with how long a node has to run between charges (this battery
would last about a week, extrapolated from the 72 h run) and how long the nodes are kept in
service. Base stations are per site, not per node, which is what makes the cost per monitored
point fall at volume.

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
5 s alert bursts (see [ADR-006](architecture-decisions.md#adr-006-poll-the-lora-interrupt-pin-on-the-esp32)).

## Safe testing

Test only with isopropyl alcohol vapour (a swab held near the sensor) and with potentiometer
signal injection on the `demo` base-station build. No open flames or smoke.
