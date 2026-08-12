$port = New-Object System.IO.Ports.SerialPort("COM8",115200,[System.IO.Ports.Parity]::None,8,[System.IO.Ports.StopBits]::One)
$port.ReadTimeout = 2000
try {
    $port.Open()
    $sw = New-Object System.IO.StreamWriter("g:\workspace\T200_ESP32\git\Esp32_wifible\_esp_serial.log", $false, [System.Text.Encoding]::UTF8)
    while($true){
        try { $line = $port.ReadLine(); $sw.WriteLine((Get-Date -Format "HH:mm:ss") + " " + $line); $sw.Flush() }
        catch {}
    }
} catch { "SERIAL LOG FAILED: $($_.Exception.Message)" }
