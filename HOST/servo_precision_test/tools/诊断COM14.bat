@echo off
chcp 65001 >nul
cd /d "%~dp0"
set PYTHONIOENCODING=utf-8
echo ============================================
echo  X3E / COM14 诊断
echo  运行前请先在网页点“断开”，或关闭网页/旧上位机
echo ============================================
python x3e_diag.py --port COM14 --probe
echo.
echo 诊断结束。按任意键关闭。
pause >nul
