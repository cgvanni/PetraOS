rem Launch Brave Browser on PetraOS (requires portable Brave in C:\Brave).
rem Install from your host PC: python tools\prep_baremetal.py --data-drive E: --brave
cd "C:\Brave"
brave.exe --no-sandbox --single-process --use-gl=angle --use-angle=vulkan --ignore-gpu-blocklist --disable-gpu-vsync --no-first-run --disable-features=OptimizationGuideModelExecution,OnDeviceModelExecution,OnDeviceModelPerformanceParams,OnDeviceModelService,OptimizationGuideOnDeviceModel --user-data-dir=C:\BraveData
