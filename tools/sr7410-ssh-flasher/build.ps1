# 一键重新编译 ARM64 静态刷写器并打包 Windows 独立 EXE
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

Write-Host "[1/2] Cross-compiling static aarch64 sr7410_flash_b via zig cc..."
python -m ziglang cc -target aarch64-linux-musl -Os -static -s -Wall -Wextra native\sr7410_flash_b.c -o assets\sr7410_flash_b

Write-Host "[2/2] Packaging standalone Windows executable via PyInstaller..."
python -m PyInstaller --noconfirm --clean --onefile --windowed `
  --name "SR7410-SSH-Flasher" `
  --icon "assets\app.ico" `
  --collect-data customtkinter `
  --add-data "assets\app.ico;assets" `
  --add-data "assets\app.png;assets" `
  --add-binary "assets\sr7410_flash_b;assets" `
  --hidden-import paramiko `
  --hidden-import cryptography `
  --hidden-import nacl `
  --hidden-import bcrypt `
  --exclude-module matplotlib --exclude-module numpy --exclude-module scipy --exclude-module cv2 `
  --exclude-module playwright --exclude-module IPython --exclude-module jedi --exclude-module unicorn `
  --exclude-module capstone --exclude-module frida --exclude-module lxml --exclude-module openpyxl `
  --exclude-module pypdf --exclude-module pypdfium2 --exclude-module ziglang `
  main.py

Get-Item "dist\SR7410-SSH-Flasher.exe" | Format-Table Name, Length, LastWriteTime
