echo f | xcopy "build-zig\app.exe" "C:\Users\Administrator\Desktop\UpdateTools.exe" /Y /F
xcopy "Cleanup.bat" "C:\Users\Administrator\Desktop" /Y /F

start "" "C:\Users\Administrator\Desktop\UpdateTools.exe" --mdt
