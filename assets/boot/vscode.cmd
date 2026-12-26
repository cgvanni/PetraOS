rem Launch Visual Studio Code on PetraOS (requires portable VS Code in C:\VSCode).
rem Install from your host PC: python tools\prep_baremetal.py --data-drive E: --vscode
cd "C:\VSCode"
Code.exe --no-sandbox --disable-gpu --user-data-dir=C:\VSCodeData --extensions-dir=C:\VSCodeData\extensions
