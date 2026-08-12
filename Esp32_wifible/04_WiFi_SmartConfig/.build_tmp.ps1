$ErrorActionPreference = 'Continue'
$env:GIT_CONFIG_COUNT = 1
$env:GIT_CONFIG_KEY_0 = 'safe.directory'
$env:GIT_CONFIG_VALUE_0 = '*'
& 'D:\ESP32\Espressif\frameworks\esp-idf-v5.1.2\export.ps1'
Set-Location 'g:\workspace\T200_ESP32\git\Esp32_wifible\04_WiFi_SmartConfig'
if ($args.Count -gt 0 -and $args[0] -eq 'add-dep') {
    idf.py add-dependency "espressif/mdns^1.1.0" 2>&1 | Select-Object -Last 20
} elseif ($args.Count -gt 0 -and $args[0] -eq 'build') {
    idf.py build 2>&1 | Select-Object -Last 80
} elseif ($args.Count -gt 0 -and $args[0] -eq 'flash') {
    idf.py -p COM8 flash 2>&1 | Select-Object -Last 25
}
