# ST6201_GT911_IPS_Screen

ESP-IDF v6.1 固件：YD-ESP32-S3-COREBOARD（WROOM-1 N16R8）驱动 4.3" 480×272 IPS 屏（ST6201 + GT911，4 线 SPI），面向电动车联网仪表盘原型。

## 功能概览

- 显示：ST6201 / 4 线 SPI / LVGL，五层单向架构（应用→抽象→中间→板级→IDF）
- 触摸：GT911（I2C）
- 姿态：ICM-42670（位模拟 I2C 现役）/ BNO055（历史保留）
- 定位：ATGM336H GNSS + NMEA 解析
- 系统：WiFi 4 槽 + SNTP、BLE、OTA（双槽签名验签 + 自动回滚 + HTTPS + 断点续传）、资源 A/B 远程下发、UDP 解锁

当前版本：**v1.0.16**（OTA 生产节奏版）

> 版本号唯一真源 = 仓库根 `version.txt`。固件 app 版本、OTA manifest 版本、
> CI 打印全部读它；升版本只改 `version.txt` 一行，打 tag `vX.Y.Z` 时 CI
> 会自动校验 tag 与真源一致（不一致即失败）。

## 构建与烧录

```bat
build.bat              :: 全量构建
build_fast.bat         :: 增量构建（秒级）
flash.bat COM5         :: 烧录到指定端口
flash_capture.bat COM5 :: 烧录 + 抓启动日志
```

环境：ESP-IDF v6.1（独立安装）、工具链 `E:/Espressif`。`managed_components/` 由 `dependencies.lock` 恢复，不在仓库内。

## 端口说明

- **COM5**：原生 USB-JTAG，零复位副作用，当前唯一在用的烧录/日志口
- COM4（CH343P）已退役并物理断开

## 安全提示

OTA 私钥与 CA 证书（`.workbuddy/keys/`）**不在本仓库内**，已通过 `.gitignore` 排除。私钥泄露等于任何人可签发恶意固件，请勿提交。

## 许可

基于 ESP-IDF template app。原模板代码为 Public Domain（CC0）；本项目新增代码遵循仓库 LICENSE。
