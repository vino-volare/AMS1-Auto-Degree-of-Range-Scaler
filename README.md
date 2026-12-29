# AMS1 Auto Degree of Range Scaler
[![GitHub Release](https://img.shields.io/github/v/release/vino-volare/AMS1-Auto-Degree-of-Range-Scaler)](https://github.com/vino-volare/AMS1-Auto-Degree-of-Range-Scaler/releases)  
A mod that automatically scales the steering rotation range for each vehicle.

[日本語README](README.ja.md)

## Requirements
- Automobilista 1
- No other mod must be placing or overriding `dinput8.dll`.

## Installation
### If you downloaded the ZIP
Extract the archive, then move the files in `artifacts\` into your AMS folder.

### If you built the project
Move the files in `target\artifacts\` into your AMS folder.

## Configuration
```ini
; in dor_scaler.ini

[Wheel]
Range=900 ; Set the controller's steering rotation range in degrees.
```

## Notes
- There is no bump stop. The steering wheel can continue to rotate past full lock.
- Check whether this mod is permitted before using it online or in a league.
- To uninstall, delete `dinput8.dll`, `dor_scaler.ini`, and `DorScaler.dll`.

## Building
### Requirements
- Windows
- Visual Studio Community edition or higher, with the Desktop development with C++ workload installed.

### Steps
1. Place `InternalsPlugin.hpp` and `RFPluginObjects.hpp` from the rF1 Plugin SDK in `.\src`.
2. Open this directory in the Visual Studio `x86 Native Tools Command Prompt` and run `build.bat`.

### Build Artifacts
The following files and directories will be generated:
```text
project/
├── dev/                            # For development
│   ├── dinput8.exp
│   ├── dinput8.lib
│   ├── DorScaler.exp
│   └── DorScaler.lib
├── output/                         # For ZIP distribution
│   └── ams1_dor_scaler.zip
├── target/                         # Package contents
│   ├── artifacts
│   │   ├── Plugins
│   │   │   └── DorScaler.dll
│   │   ├── dinput8.dll
│   │   └── dor_scaler.ini
│   ├── README.md
│   └── LICENSE.md
```
