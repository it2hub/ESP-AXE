[![](https://dcbadge.vercel.app/api/server/3E8ca2dkcC)](https://discord.gg/3E8ca2dkcC)

![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/skot/esp-miner/total)
![GitHub commit activity](https://img.shields.io/github/commit-activity/t/skot/esp-miner)
![GitHub contributors](https://img.shields.io/github/contributors/skot/esp-miner)

![Alt](https://repobeats.axiom.co/api/embed/9830d39ca088153c7db39a7c0e1645c62a0454fd.svg "Repobeats analytics image")


# ESP-Miner
esp-miner is open source ESP32 firmware for the [Bitaxe](https://github.com/skot/bitaxe)

If you are looking for premade images to load on your Bitaxe, check out the [releases](https://github.com/bitaxeorg/ESP-Miner/releases) page. Maybe you want [instructions](https://github.com/bitaxeorg/ESP-Miner/blob/master/flashing.md) for loading factory images.

# Bitaxetool
We also have a command line python tool for flashing Bitaxe and updating the config called Bitaxetool 

**Bitaxetool Requires Python3.4 or later and pip**

Install bitaxetool from pip. pip is included with Python 3.4 but if you need to install it check <https://pip.pypa.io/en/stable/installation/>

```
pip install --upgrade bitaxetool
```
The bitaxetool includes all necessary library for flashing the binaries to the Bitaxe Hardware.

- Flash a "factory" image to a Bitaxe to reset to factory settings. Make sure to choose an image built for your hardware version (401) in this case:

```
bitaxetool --firmware ./esp-miner-factory-401-v2.4.2.bin
```
- Flash just the NVS config to a bitaxe:

```
bitaxetool --config ./config-401.cvs
```
- Flash both a factory image _and_ a config to your Bitaxe: note the settings in the config file will overwrite the config already baked into the factory image:

```
bitaxetool --config ./config-401.cvs --firmware ./esp-miner-factory-401-v2.4.2.bin
```

## AxeOS API
The esp-miner UI is called AxeOS and provides an API to expose actions and information.

For more details take a look at `main/http_server/http_server.c`.

Things that can be done are:
  
  - Get System Info
  - Get Swarm Info
  - Update Swarm
  - Swarm Options
  - System Restart Action
  - Update System Settings Action
  - System Options
  - Update OTA Firmware
  - Update OTA WWW
  - WebSocket

Some API examples in curl:
  ```bash
  # Get system information
  curl http://YOUR-BITAXE-IP/api/system/info
  ```
  ```bash
  # Get swarm information
  curl http://YOUR-BITAXE-IP/api/swarm/info
  ```
  ```bash
  # System restart action
  curl -X POST http://YOUR-BITAXE-IP/api/system/restart
  ```

## Administration

The firmware hosts a small web server on port 80 for administrative purposes. Once the Bitaxe device is connected to the local network, the admin web front end may be accessed via a web browser connected to the same network at `http://<IP>`, replacing `IP` with the LAN IP address of the Bitaxe device, or `http://bitaxe`, provided your network supports mDNS configuration.

### Recovery

In the event that the admin web front end is inaccessible, for example because of an unsuccessful firmware update (`www.bin`), a recovery page can be accessed at `http://<IP>/recovery`.

### Unlock Settings

In order to unlock the Input fields for ASIC Frequency and ASIC Core Voltage you need to append `?oc` to the end of the settings tab URL in your browser. Be aware that without additional cooling overclocking can overheat and/or damage your Bitaxe.

### ASIC temperature target

Enable **Automatic Fan Control** in Settings and enter a target from **30–70°C**. The controller adjusts the fan within **10–100% PWM** at the configured ASIC frequency. Leaving the target empty selects the original automatic fan curve. When the fan reaches a limit and the temperature still differs from the target, the Dashboard shows the limit. The existing overheat protection can override PWM and frequency.

| Board | ASICs | Temperature used for control | Fan RPM channels |
| --- | ---: | --- | ---: |
| Ultra, revision 207 | 1 | EMC2101 external board thermodiode near the ASIC | 1 |
| Ultra and Supra, revisions 402–499 | 1 | EMC2101 external thermodiode | 1 |
| Ultra and Supra, other revisions | 1 | EMC2101 controller temperature plus 5°C | 1 |
| Gamma | 1 | EMC2101 ASIC diode | 1 |
| Gamma Turbo | 2 | Higher of the two EMC2103 ASIC diode readings | 1 |
| HEX and SupraHEX | 6 | Higher of the two TMP1075 board sensor readings | 2 |

The achievable temperature range depends on the board, heatsink, fan, ambient temperature, and ASIC power. Check the reported RPM at low PWM on the installed fan. On supported dual-fan boards, both channels receive the same duty and the Dashboard shows each channel's RPM.

## Development

### Prerequisites

- Install and activate ESP-IDF v5.4.4 for `esp32s3`, matching the GitHub build: https://docs.espressif.com/projects/esp-idf/en/v5.4.4/esp32s3/get-started/
- Install Node.js 22 and npm from https://nodejs.org/en/download
- (Optional) Install the ESP-IDF extension for VSCode from https://marketplace.visualstudio.com/items?itemName=espressif.esp-idf-extension

### Building

At the root of the repository, run:
```sh
idf.py set-target esp32s3
idf.py build
```

Set the target once for a new checkout. The build produces `build/esp-miner.bin` and `build/www.bin` for Web updates. To create a factory image from the build in PowerShell or a Unix shell, run:
```sh
idf.py merge-bin -o esp-miner-merged.bin
```

Note: if using VSCode, you may have to configure the settings.json file to match your esp hardware version. For example, if your bitaxe has something other than an esp32-s3, you will need to change the version in the `.vscode/settings.json` file.

### Regression checks

Run the controller and simulated I²C hardware tests with a host C compiler available:

```sh
python -B test/host/run_fan_control_tests.py
python -B test/host/run_thermal_dispatch_tests.py
```

The firmware workflow also runs the host networking checks and builds the web interface and firmware. [CI workflow](.github/workflows/build.yml)

### Flashing

With the bitaxe connected to your computer via USB, run:

```
bitaxetool --config ./config-xxx.cvs --firmware ./build/esp-miner-merged.bin
```

where xxx is the config file for your hardware version. You can see the list of available config files in the root of the repository.

Note: if you are developing within a dev container, you will need to run the bitaxetool command from outside the container. Otherwise, you will get an error about the device not being found.

## Attributions

The display font is Portfolio 6x8 from https://int10h.org/oldschool-pc-fonts/ by VileR.
