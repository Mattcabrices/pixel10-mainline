# Run on the PC: chat and code with the 35B on the phone.   USB: qwen.ps1     Wi-Fi: qwen.ps1 -Address 192.168.1.23
param([string]$Address)
if (-not $Address) { $Address = & 'C:\Program Files\Git\bin\bash.exe' "$PSScriptRoot/phone-ssh.sh" --addr }
python -I "$PSScriptRoot\..\ai\harness\qwen.py" $Address
