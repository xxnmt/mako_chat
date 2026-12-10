@echo off
rem 启动本地 LLM 中转（默认 127.0.0.1:8787）。把 setting.json 里的 api.deepseek_base_url 设成 http://127.0.0.1:8787 即可。
setlocal
cd /d "%~dp0"
set PYTHONIOENCODING=utf-8
where python >nul 2>nul
if errorlevel 1 (
  echo [relay] 没找到 python，请把 python 加入 PATH 或直接用完整路径运行 relay.py
  pause
  exit /b 1
)
python relay.py --config relay.json
pause
