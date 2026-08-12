# 激活 ESP-IDF v5.1.2 环境并编译烧录
$env:IDF_PATH = 'D:\ESP32\Espressif\frameworks\esp-idf-v5.1.2'
$env:IDF_TOOLS_PATH = 'D:\ESP32\Espressif'
Set-Location 'D:\ESP32\Espressif\frameworks\esp-idf-v5.1.2'
& .\export.ps1
Set-Location 'g:\workspace\T200_ESP32\git\Esp32_wifible\04_WiFi_SmartConfig'
idf.py build
if ($LASTEXITCODE -ne 0) { Write-Output 'BUILD FAILED'; exit 1 }
Write-Output 'BUILD OK, flashing...'
idf.py -p COM8 flash
