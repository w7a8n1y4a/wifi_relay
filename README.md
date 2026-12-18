# wifi-relay

Controls a relay or transistor over Wi-Fi with PWM, timed pulses, and scheduled commands.

Parameter | Implementation
-- | --
Type | actor
Platforms | esp8266, esp32, esp32s2, esp32s3, esp32s31, esp32c2, esp32c3, esp32c5, esp32c6, esp32c61
Contract version | v1

## Schema

<div align="center"><img align="center" src="https://minio.pepemoss.com/public-data/schema/wifi_relay.png"></div>

## Work algorithm

The relay starts inactive. Send a JSON object of up to 256 bytes to `relay_command`. Duty ranges from `0` to `65536`. Use `0` or `65536` for a mechanical relay. Intermediate values are intended for transistor drivers. `duration` is in milliseconds and `time_run` is a Unix timestamp in milliseconds.

| Command | Result |
| --- | --- |
| `set` | Holds the requested duty |
| `duration` | Holds the duty for the specified duration, then switches off |
| `timer` | Starts a pulse at the specified time after clock sync. Requires `FF_TIMER_COMMAND_ENABLE=true` |

The device publishes its last accepted command on `last_command` every 5 seconds. The initial report is `null`. Pepeunit provides the standard V1 state, logs, environment update, topic update, OTA, and reset topics.

## Installation

1. Create a Wi-Fi Relay Unit in Pepeunit. Select the tag manually under **Version** and choose `wifi-relay-CHIP.bin` for your device's chip under **Release asset**. The same file is used for USB installation and OTA updates.
2. In **Environment variables**, enter the network name in `PUC_WIFI_SSID` and the password in `PUC_WIFI_PASS`. Leave the password empty for an open network. Set `PIN_RELAY` to the GPIO wired to the relay and `RELAY_ACTIVE_LOW=true` for an active-low module. Save the settings.
3. In **Unit files**, download the selected firmware and `.env`. Connect the board over USB. Erase its flash, then write both files from your download directory. [Install esptool](https://docs.espressif.com/projects/esptool/en/latest/esp32/installation.html).

   The erase step deletes all existing data on the board's flash. For ESP32-S31, use esptool 5.3.0 or later. [esptool 5.3.0 release notes](https://github.com/espressif/esptool/releases/tag/v5.3.0).

   ```sh
   esptool --port PORT --after no-reset erase-flash &&
   esptool --port PORT --after no-reset write-flash 0x0 wifi-relay-CHIP.bin &&
   esptool --port PORT write-flash 0x1C000 .env
   ```

   Replace `PORT` with the device's serial port and `CHIP` with the chip name in the downloaded filename. For ESP8266, write `.env` at `0x11000` instead.
4. Check that the Unit appears online in Pepeunit.

When `PIN_RELAY=-1`, the firmware uses the default GPIO for its platform.

| Platform | Default GPIO |
| --- | ---: |
| `esp8266` | 5 |
| `esp32` | 23 |
| `esp32s2` | 16 |
| `esp32s3` | 16 |
| `esp32s31` | 16 |
| `esp32c2` | 4 |
| `esp32c3` | 4 |
| `esp32c5` | 4 |
| `esp32c6` | 18 |
| `esp32c61` | 4 |

## Environment

| Name | Type | Default | Description |
| --- | --- | --- | --- |
| `PIN_RELAY` | `int` | `-1` | PWM output GPIO wired to the relay. Use -1 to select the firmware default. |
| `PIN_RELAY_PWM_FREQUENCY` | `int` | `10000` | Relay PWM carrier frequency. |
| `RELAY_ACTIVE_LOW` | `bool` | `false` | Invert the relay PWM output for an active-low module. |
| `FF_TIMER_COMMAND_ENABLE` | `bool` | `false` | Enable absolute-time timer commands after clock sync. |
| `PUC_WIFI_SSID` | `string` | — | Wi-Fi network name. |
| `PUC_WIFI_PASS` | `string` | — | Wi-Fi password. Leave empty for an open network. |

## Input

| Topic | Type | QoS | Description |
| --- | --- | --- | --- |
| `relay_command` | `object` | `1` | Set relay duty, apply it for a duration, or schedule a pulse. |
| `update` | `object` | `1` | Update the Unit program to the specified version. |
| `env_update` | `object` | `1` | Download and apply the current .env. |
| `io_topics_update` | `object` | `1` | Download the current io_topics.yml and update subscriptions. |
| `log_sync` | `object` | `1` | Send stored logs through the log Output. |
| `reset` | `object` | `1` | Restart the device or program. |

### Commands

- `relay_command` · `Turn on`, `Turn off`, `Pulse for 3 seconds`

## Output

| Topic | Type | QoS | Description |
| --- | --- | --- | --- |
| `last_command` | `object` | `0` | Last accepted relay command, or null before the first command. |
| `state` | `object` | `0` | Report the program version and system state. |
| `log` | `array` | `0` | Send a batch of log entries. |
