# PBEM00（OPPO R17）LineageOS 24.0 设备树

本仓包含 OPPO R17（PBEM00，Snapdragon 670 / SDM670）的 LineageOS 24.0（Android 17）设备配置、板级 HAL 源码与系统集成文件。

## 目录结构

| 路径 | 说明 |
|---|---|
| `audio/` | 音频策略、音量表与 ALSA 混音配置 |
| `audio-aidl/` | 基于 tinyalsa 的 AIDL 音频 HAL，包含核心、音效、经典蓝牙、子混音、USB 与 stub 模块 |
| `audio-hal-adapter/` | 音频 HAL 厂商参数适配服务（`IHalAdapterVendorExtension`） |
| `bluetooth-hci-kernel/` | 经由内核 HCI 传输的 AIDL 蓝牙 HAL 服务 |
| `fingerprint/` | 指纹 HAL 服务与屏下指纹支持 |
| `gps/` | GPS / IZAT 配置 |
| `interfaces/` | 指纹 HAL 接口定义 |
| `libshims/` | IMS 兼容性 shim 库 |
| `lights/` | 基于 sysfs 的 AIDL 背光服务 |
| `overlays/` | 产品资源叠加层（框架、Lineage SDK、SystemUI、Telephony、运营商配置） |
| `sepolicy/vendor/` | vendor SELinux 策略 |
| `init/` | init 脚本、`fstab.qcom` 与 `ueventd.qcom.rc` |
| `configs/` | 传感器、权限、功耗提示与公共库配置 |
| `wifi/` | WLAN 与 supplicant 配置 |
| `releasetools/` | OTA 安装脚本 |
| `extract-files.sh`、`setup-makefiles.sh`、`proprietary-files.txt` | 从原厂固件提取 vendor 文件的脚本与清单 |

`Android.mk` 引用 vendor 仓 `vendor/oppo/PBEM00/opensource/` 下的组件构建规则（Mesa 图形栈与 WebRTC 音频预处理），并负责将预编译内核与设备树组装为 `$(PRODUCT_OUT)/kernel`。

## 依赖仓库

| 仓库 | 检出路径 |
|---|---|
| `android_device_oppo_PBEM00`（本仓） | `device/oppo/PBEM00` |
| `proprietary_vendor_oppo_PBEM00` | `vendor/oppo/PBEM00` |
| `sdm670-kernel-prebuilts` | `device/oppo/PBEM00-kernel` |

ROM 树通过 [manifest](https://github.com/PBEM00-ACK-7-3-project/manifest) 仓提供的 `pbem00.xml` 同步。内核源码单独维护在 [android-linux-7.3-kernel-sdm670](https://github.com/PBEM00-ACK-7-3-project/android-linux-7.3-kernel-sdm670)。

## 构建

在 LineageOS 24.0 源码树中完成 manifest 同步后执行：

```sh
source build/envsetup.sh
lunch lineage_PBEM00-userdebug
m bacon
```

构建目标为 `lineage_PBEM00`，可选变体为 `user`、`userdebug`、`eng`；产物位于 `out/target/product/PBEM00/`。

## 说明

- 内核镜像与 SoC 设备树由 `device/oppo/PBEM00-kernel` 下的 `Image.gz` 与 `dtbs/soc.dtb` 提供，对应内核源码的构建产物为 `Image.gz` 与 `arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-soc.dtb`。更新内核后需同步更新该预编译仓中的两项文件。
- `proprietary-files.txt` 对应原厂 `PBEM00-user 10 QKQ1.190918.001 1638515255 release-keys` 固件，原厂文件由 `extract-files.sh` 提取；新实现以源码交付，规则见 vendor 仓 `CONTRIBUTING.md`。
- 各文件保留原有的 SPDX 与版权声明。
