@echo off
setlocal
set "__COMPAT_LAYER=%__COMPAT_LAYER% HIGHDPIAWARE"
pushd "%~dp0"
set "sku=RA3_chinese_t_1.12.SkuDef"
if not exist "%sku%" set "sku=RA3_english_1.12.SkuDef"
start "" /D "%~dp0." ".\Data\ra3_1.12.fps.exe" -config "%~dp0%sku%" %*
popd
