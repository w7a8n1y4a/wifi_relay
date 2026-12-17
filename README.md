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

| Command | Example | Result |
| --- | --- | --- |
| `set` | `{"command_type":"set","target_duty":65536}` | Holds the requested duty |
| `duration` | `{"command_type":"duration","target_duty":65536,"duration":3000}` | Holds the duty for 3 seconds, then switches off |
| `timer` | `{"command_type":"timer","target_duty":65536,"duration":1000,"time_run":1893456000000}` | Starts a pulse at the specified time after clock sync. Requires `FF_TIMER_COMMAND_ENABLE=true` |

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

```json
{
  "PIN_RELAY": {
    "type": "int",
    "min": -1,
    "max": 48,
    "default": -1,
    "description": "PWM output GPIO wired to the relay. Use -1 to select the firmware default.",
    "optional": false,
    "nullable": false
  },
  "PIN_RELAY_PWM_FREQUENCY": {
    "type": "int",
    "min": 1,
    "max": 10000,
    "unit": "Hz",
    "default": 10000,
    "description": "Relay PWM carrier frequency.",
    "optional": false,
    "nullable": false
  },
  "RELAY_ACTIVE_LOW": {
    "type": "bool",
    "enum": [
      false,
      true
    ],
    "default": false,
    "description": "Invert the relay PWM output for an active-low module.",
    "optional": false,
    "nullable": false
  },
  "FF_TIMER_COMMAND_ENABLE": {
    "type": "bool",
    "enum": [
      false,
      true
    ],
    "default": false,
    "description": "Enable absolute-time timer commands after clock sync.",
    "optional": false,
    "nullable": false
  },
  "PUC_WIFI_SSID": {
    "type": "string",
    "max_length": 32,
    "example": "<SSID>",
    "description": "Wi-Fi network name.",
    "optional": false,
    "nullable": false
  },
  "PUC_WIFI_PASS": {
    "type": "string",
    "max_length": 64,
    "optional": true,
    "secret": true,
    "example": "<PASSWORD>",
    "description": "Wi-Fi password. Leave empty for an open network.",
    "nullable": false
  }
}
```

## Input

```json
{
  "relay_command": {
    "type": "object",
    "codec": "json",
    "qos": 1,
    "description": "Set relay duty, apply it for a duration, or schedule a pulse.",
    "examples": {
      "Turn on": {
        "command_type": "set",
        "target_duty": 65536
      },
      "Turn off": {
        "command_type": "set",
        "target_duty": 0
      },
      "Pulse for 3 seconds": {
        "command_type": "duration",
        "target_duty": 65536,
        "duration": 3000
      }
    },
    "fields": {
      "command_type": {
        "type": "string",
        "enum": [
          "set",
          "duration",
          "timer"
        ],
        "max_bytes": 8,
        "optional": false,
        "nullable": false
      },
      "target_duty": {
        "type": "int",
        "min": 0,
        "max": 65536,
        "optional": false,
        "nullable": false
      },
      "duration": {
        "type": "int",
        "min": 0,
        "max": 86400000,
        "unit": "ms",
        "optional": true,
        "description": "Pulse length. Required for duration and timer commands.",
        "nullable": false
      },
      "time_run": {
        "type": "int",
        "min": 0,
        "max": 9007199254740991,
        "unit": "ms",
        "optional": true,
        "description": "Unix start time. Required for timer commands.",
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false
  },
  "update": {
    "type": "object",
    "qos": 1,
    "description": "Update the Unit program to the specified version.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "Update"
        ],
        "optional": false,
        "nullable": false
      },
      "pu_tag_version": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      },
      "asset_url": {
        "type": "string",
        "max_bytes": 2048,
        "optional": false,
        "nullable": false
      },
      "asset_name": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "env_update": {
    "type": "object",
    "qos": 1,
    "description": "Download and apply the current .env.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "EnvUpdate"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "io_topics_update": {
    "type": "object",
    "qos": 1,
    "description": "Download the current io_topics.yml and update subscriptions.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "IOTopicsUpdate"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "log_sync": {
    "type": "object",
    "qos": 1,
    "description": "Send stored logs through the log Output.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "LogSync"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "reset": {
    "type": "object",
    "qos": 1,
    "description": "Restart the device or program.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "Reset"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  }
}
```

## Output

```json
{
  "last_command": {
    "type": "object",
    "codec": "json",
    "nullable": true,
    "description": "Last accepted relay command, or null before the first command.",
    "fields": {
      "command_type": {
        "type": "string",
        "enum": [
          "set",
          "duration",
          "timer"
        ],
        "max_bytes": 8,
        "optional": false,
        "nullable": false
      },
      "target_duty": {
        "type": "int",
        "min": 0,
        "max": 65536,
        "optional": false,
        "nullable": false
      },
      "duration": {
        "type": "int",
        "min": 0,
        "max": 86400000,
        "unit": "ms",
        "optional": true,
        "nullable": false
      },
      "time_run": {
        "type": "int",
        "min": 0,
        "max": 9007199254740991,
        "unit": "ms",
        "optional": true,
        "nullable": false
      },
      "time": {
        "type": "int",
        "min": 0,
        "max": 9007199254740991,
        "unit": "ms",
        "optional": true,
        "description": "Command reception time as Unix milliseconds, if the clock was synchronized.",
        "nullable": false
      }
    },
    "optional": false,
    "extra": false,
    "qos": 0,
    "routing": "broadcast"
  },
  "state": {
    "type": "object",
    "description": "Report the program version and system state.",
    "fields": {
      "pu_tag_version": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      },
      "time": {
        "type": "object",
        "optional": true,
        "fields": {
          "uptime": {
            "type": "int",
            "min": 0,
            "unit": "ms",
            "optional": true,
            "description": "Time elapsed since the Unit client initialized.",
            "nullable": false,
            "max": 9223372036854775807
          },
          "current_datetime": {
            "type": "int",
            "min": 0,
            "unit": "ms",
            "optional": true,
            "description": "Current device time in milliseconds since the Unix epoch.",
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      },
      "memory": {
        "type": "object",
        "optional": true,
        "fields": {
          "ram_free": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "ram_size": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "flash_free": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "flash_size": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      },
      "network": {
        "type": "object",
        "optional": true,
        "fields": {
          "ip": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          },
          "netmask": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          },
          "gateway": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          }
        },
        "nullable": false,
        "extra": false
      },
      "cpu": {
        "type": "object",
        "optional": true,
        "fields": {
          "frequency": {
            "type": "int",
            "min": 0,
            "unit": "Hz",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "cores": {
            "type": "int",
            "min": 1,
            "optional": true,
            "description": "Number of logical CPU cores.",
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json",
    "qos": 0,
    "routing": "broadcast"
  },
  "log": {
    "type": "array",
    "description": "Send a batch of log entries.",
    "min_items": 1,
    "items": {
      "type": "object",
      "fields": {
        "level": {
          "type": "string",
          "max_bytes": 16,
          "enum": [
            "Debug",
            "Info",
            "Warning",
            "Error",
            "Critical"
          ],
          "optional": false,
          "nullable": false
        },
        "text": {
          "type": "string",
          "max_bytes": 4096,
          "optional": false,
          "nullable": false
        },
        "create_datetime": {
          "type": "string",
          "max_bytes": 64,
          "optional": true,
          "nullable": false
        }
      },
      "optional": false,
      "nullable": false,
      "extra": false
    },
    "optional": false,
    "nullable": false,
    "codec": "json",
    "qos": 0,
    "routing": "broadcast"
  }
}
```
