# Cab unit wiring

![Cab unit wiring](wiring.png)

(The same drawing as a scalable file: [wiring.svg](wiring.svg).)

## Power (12 V in → 5 V for the ESP32)

| From | To | Part / note |
|------|----|-------------|
| Tractor +12 V (switched) | Fuse | **1 A** fuse (**2 A** if the same feed also powers the towers) |
| Fuse | TVS **1.5KE20A** → GND | **Band (cathode) to +12 V** |
| Fuse | D1 **1N5819** | **Band toward the regulator** (blocks reversed power) |
| After D1 ("protected 12 V") | **47 µF 35 V** → GND | Stripe (−) to GND |
| After D1 | **TSR 1-2450** pin 1 (IN) | Pin 2 = GND, pin 3 = 5 V OUT |
| TSR pin 3 (5 V) | **10 µF** → GND | Stripe (−) to GND |
| TSR pin 3 | D2 **1N5819** → ESP32-POE **+5V** | **Band toward the ESP32** |
| GND rail | ESP32-POE **GND** | All grounds join: supply, ESP32, CAN module, buzzer transistor |

Unplug the 12 V while the ESP32 is on USB for programming.

## CAN module (SN65HVD230)

| Module pin | ESP32-POE pin |
|------------|---------------|
| 3V3 | **+3.3V** |
| GND | **GND** |
| CTX | **GPIO4** |
| CRX | **GPIO36** (labelled GPI36) |
| CANH / CANL | To the trunk, twisted pair |

**Keep R2 (120 Ω) fitted** on the cab unit's module. The cab is one end of the bus.

Trunk plug (Deutsch DT 4-pin): **1 = +12 V, 2 = GND, 3 = CANH, 4 = CANL**.

## Buzzer (12 V active)

| From | To |
|------|----|
| Protected 12 V (after D1) | Buzzer **+** |
| Buzzer **−** | PN2222 **collector** |
| PN2222 **emitter** | GND |
| ESP32 **GPIO32** | **1 kΩ** → PN2222 **base** |
| **1N4148** across the buzzer | **Band to +12 V** (only needed for a magnetic/electromagnetic buzzer; harmless otherwise) |

PN2222 / 2N2222 plastic (TO-92), flat face toward you, legs down: **E – B – C**.
Metal-can 2N2222: the tab marks the emitter.

The firmware is set for a 12 V active buzzer: `#define BUZZER_PASSIVE 0` in `cab_monitor.ino`.
For the small 5 V passive Soberton buzzer instead, set it to `1` and feed the buzzer from 5 V.

**Check GPIO32 is on your board's side header.** If it isn't, use **GPIO33**
and change `BUZZER_PIN` to 33. Don't use GPIO16 or GPIO17 (Ethernet clock on this board).

## Checks before plugging in the ESP32
1. 12 V on, no ESP32: **TSR pin 3 = about 5.0 V**, and **after D2 = about 4.7 V**.
2. Power off: **CANH to CANL** measured anywhere on the bus = **about 60 Ω** once the far-end tower is connected
   (120 Ω with only the cab unit).
3. On boot the buzzer gives **one short beep**.
