# OPPO R17 · Android 设备树

`device/oppo/PBEM00` 定义了 LineageOS 24.0 的 `lineage_PBEM00` 产品。这里负责 Android 如何启动服务、访问硬件和装配系统。要修改引脚、供电或总线上的硬件节点，请转到 [内核设备树](https://github.com/PBEM00-ACK-7-3-project/android-linux-7.3-kernel-sdm670/tree/android18-7.3-lts/arch/arm64/boot/dts/qcom/pbem00)。

## 跟着产品定义读代码

1. [`AndroidProducts.mk`](AndroidProducts.mk) 注册产品和构建变体。[`lineage_PBEM00.mk`](lineage_PBEM00.mk) 定义产品标识，[`BoardConfig.mk`](BoardConfig.mk) 描述架构、分区和启动参数。
2. [`device.mk`](device.mk) 选择要安装的模块和配置，并引入 `vendor/oppo/PBEM00/PBEM00-vendor.mk`。如果代码已经编译、系统里却找不到服务，先检查这里有没有选入对应的模块。
3. [`Android.mk`](Android.mk) 引入 Vendor 的 Mesa 与 WebRTC 预处理构建规则，并将 `Image.gz` 和 `dtbs/soc.dtb` 依次拼接为 `$(PRODUCT_OUT)/kernel`。

## 按功能定位

| 功能 | 实现与配置 |
| --- | --- |
| 音频播放、采集、效果和厂商参数 | [AIDL 服务](audio-aidl/) · [音频策略与混音](audio/) · [参数适配](audio-hal-adapter/) |
| 蓝牙和无线网络 | [内核 HCI 服务](bluetooth-hci-kernel/) · [WLAN 配置](wifi/) |
| 指纹与背光 | [指纹服务](fingerprint/) · [接口](interfaces/) · [背光服务](lights/) |
| 振动 | [evdev 力反馈服务](vibrator/) · [驱动加载列表](kernel/modules.load.vendor) |
| 早期启动、挂载和设备权限 | [init 脚本](init/) · [fstab](init/fstab.qcom) · [设备节点规则](init/ueventd.qcom.rc) |
| 电源管理与内核模块 | [IPower V7](power/) · [启动后入口](init/init.qcom.post_boot.sh) · [两阶段模块装配](kernel/stage-modules.py) |
| USB 与 OTG | [TCPM 端口 HAL](usb/port/) · [ConfigFS Gadget HAL](usb/gadget/) · [板级初始化](init/init.pbem00.usb.rc) |
| 传感器 | [Sensors AIDL V3 与 Registry 源码](https://github.com/PBEM00-ACK-7-3-project/proprietary_vendor_oppo_PBEM00/tree/lineage-24.0/opensource/sensors-ssc) · [产品选型](device.mk) · [SELinux 访问规则](sepolicy/vendor/hal_sensors_pbem00.te) |
| 接口声明与访问控制 | [VINTF](manifest.xml) · [兼容性矩阵](compatibility_matrix.xml) · [SELinux](sepolicy/vendor/) |
| 资源覆盖与 OTA | [资源叠加](overlays/) · [releasetools](releasetools/) |

当前分支的接口声明分别是 [Audio Core V4](audio-aidl/audio_core_default.xml)、[Audio Effect V4](audio-aidl/audio_effect_factory.xml)、[Bluetooth Audio V6](audio-aidl/bluetooth_audio.xml) 和 [Light V3](lights/lights-default.xml)。迁移旧版实现时，请同时检查 [`audio-aidl/Android.bp`](audio-aidl/Android.bp) 的 NDK 依赖与对应服务的 VINTF 声明。版本一致只是构建和注册的前提，不能代替播放、录音或蓝牙通话测试。

音频服务通过标准 Soong 依赖链接 `libalsautils` 与 `libtinyalsa` 的 vendor 变体，TinyALSA 库安装到 `/vendor/lib64/libtinyalsa.so`。配套[项目清单](https://github.com/PBEM00-ACK-7-3-project/manifest)在 `external/tinyalsa` 检出包含 mixer 初始化修复的新版完整源码，直接替换旧实现，不提供旧 ABI 兼容层。相关源码模块须使用新版头文件重新构建；不使用私有运行库目录或重链接脚本。

## 振动

产品选择 `android.hardware.vibrator-service.evdev`，声明 `android.hardware.vibrator.IVibrator/default` V4。服务通过 Linux evdev 力反馈接口访问 PM660 触觉设备；内核须启用 `qcom_pmi8998_haptics` 模块并包含配套板级设备树配置。原厂振动服务不再安装。

在完整的 LineageOS 24 / Android 17 源码树中选择本产品后，可通过标准构建入口编译：

```sh
m android.hardware.vibrator-service.evdev
```

模块将可执行文件安装到 `/vendor/bin/hw`，并随模块安装 init 和 VINTF 配置。播放由单个事件驱动线程管理，空闲时阻塞等待，不进行设备轮询；后端断开后在后续请求中重新发现设备。

## 传感器

产品选择 `android.hardware.sensors-service.ssc` 和 `sns-registry`。前者提供 `android.hardware.sensors.ISensors/default` V3，通过 QRTR 访问 SSC；后者由 init 独立管理，通过 FastRPC 提供只读 Registry。服务的 rc 与 VINTF 片段随 Vendor 源码模块安装，旧 MultiHAL、HIDL Sensors 声明和 `sensors.qti` 启动入口不再安装。

对外枚举 13 项传感器。累计计步只使用 LSM6DSM 硬件计数器，不声明单步检测功能；地磁旋转向量原样传递 DSP 输出。SensorLab 是使用 Android `SensorManager` 的可选客户端，不随产品默认安装，也不参与 HAL 或 Registry 的生命周期。

## USB 与 OTG

USB HAL 对齐 Android 17 的冻结接口：端口使用 `android.hardware.usb-V4-ndk`，Gadget 使用 `android.hardware.usb.gadget-V2-ndk`，VINTF 分别声明 4 和 2。对应冻结 hash 为 `ca79731ecd4883f25ba6006939b4736d31a163fd` 和 `e477897d6c4005509cadabfab42cc46cc43dab84`；接口来自平台的 `hardware/interfaces/usb/aidl/` 与 `hardware/interfaces/usb/gadget/aidl/`，不在设备仓复制另一份定义。

- `android.hardware.usb-service.tcpm` 读取 Linux Type-C 状态，通过标准 Type-C 属性请求角色切换；TCPM 和内核负责协商与 VBUS，不直接写 PMIC 或强制 `usb_role`。端口变化由内核事件通知，不做空闲轮询。
- `android.hardware.usb.gadget-service.configfs` 独占 Gadget 组合，支持 NONE、ADB、MTP、PTP、MIDI、RNDIS 和 NCM，以及单一用途加 ADB。MTP/PTP 使用 FunctionFS；只有所需实例的描述符和端点全部就绪才绑定 UDC。事件监视不轮询传输数据。Gadget V2 的 `CTRL` 没有板级后端，明确返回不支持。
- [`init.pbem00.usb.rc`](init/init.pbem00.usb.rc) 创建函数与挂载点；旧高通 USB 属性脚本不再安装或导入。离线充电不持久改写用户用途。网络共享使用 Android 软件/BPF 路径，不安装旧 IPA/IPACM/QTI 装配。
- [`fstab.qcom`](init/fstab.qcom) 按 `a600000.ssusb` 控制器子树匹配 OTG 存储，避免依赖易变的 xHCI 实例编号。内核须包含配套 PM660 同方向 CC 更新修复及 RNDIS ConfigFS 支持。

在完整的 LineageOS 24 / Android 17 源码树中选择本产品后，可单独构建两个服务：

```sh
m android.hardware.usb-service.tcpm android.hardware.usb.gadget-service.configfs
```

模块的 rc、VINTF 和 SELinux 文件标签须随服务名一致更新。接口代际对齐不代表板上支持所有可选功能；未具备后端的端口复位、污染检测和功率限制等请求返回不支持。验收应分别检查电脑端用途切换、OTG 外设枚举和持续供电，不能以进程存在代替。

## 检查配套仓库

按 [本地 manifest](https://github.com/PBEM00-ACK-7-3-project/manifest) 同步后，在 Android 源码树根目录运行：

```sh
for f in device/oppo/PBEM00/lineage_PBEM00.mk \
         vendor/oppo/PBEM00/PBEM00-vendor.mk \
         vendor/oppo/PBEM00/opensource/mesa/mesa.mk \
         vendor/oppo/PBEM00/opensource/audio-preprocessing/audio-preprocessing.mk \
         device/oppo/PBEM00-kernel/Image.gz \
         device/oppo/PBEM00-kernel/dtbs/soc.dtb; do
  test -s "$f" || printf 'Missing or empty: %s\n' "$f"
done
```

没有输出表示这些输入均存在且非空，不表示整机已构建。产品声明了 `user`、`userdebug` 和 `eng` 三种变体，平台构建还需要完整的 LineageOS 源码树。

## 启动与模块配对

本分支的分区大小和 fstab 对应 **128 GB、已有独立 ext4 metadata 分区** 的 PBEM00。fstab 不会自动创建分区，不能套用到其他 GPT。`init.qcom.post_boot.sh` 仅通知 `vendor.post_boot.parsed=1`；不再写旧版 ZRAM、CPU 最低频率或总线参数。`IPower/default` 使用 V7，未实现的 boost、模式和提示会话不对外宣称支持。

按[内核构建说明](https://github.com/PBEM00-ACK-7-3-project/android-linux-7.3-kernel-sdm670/blob/android18-7.3-lts/README.md) 构建 `Image.gz`、DTB、DTBO 和模块。以下命令在本仓根目录执行，`KERNEL` 指向内核构建树，`OUT` 指向仓外的新目录。需要 Python 3、kmod 和 OpenSSL。

```sh
make -C "$KERNEL" ARCH=arm64 LLVM=1 modules_install \
    INSTALL_MOD_STRIP=1 INSTALL_MOD_PATH="$OUT/modinst"
python3 -I kernel/stage-modules.py "$KERNEL" "$OUT/modinst" "$OUT/stage"
```

工具读取该次构建的 `kernel.release`、`Image`、`System.map` 和签名证书，校验模块签名、版本、加载根和依赖闭包。输出 `stage/ramdisk/lib/modules/` 与 `stage/vendor/lib/modules/`，分别供首阶段 ramdisk 与 Vendor 装配使用，不会自动刷机。`gpucc_sdm845` 必须紧跟首阶段的 `gcc_sdm845`，否则 Adreno SMMU 可能无法及时注册。Vendor 在 CPU 调频前加载 `icc_osm_l3`。重新构建时请同步更换内核和这两棵模块树，不能仅按版本名复用旧包。

## 实机核验

- 用 `getprop vendor.post_boot.parsed` 检查启动脚本完成标记；两簇正常默认下限均为 300000 kHz。
- `ro.surface_flinger.supports_background_blur` 必须是 `1`：[LineageOS 24 合成器](https://github.com/LineageOS/android_frameworks_native/blob/2366c0f273df2d37a667e96c1c267d3459bf4568/services/surfaceflinger/SurfaceFlinger.cpp#L552-L555) 用 `atoi()`，`true` 会被当成 0。解锁后从桌面下拉，核对 `NotificationShade` 图层的 `background_blur_radius` 及底图细节，不能仅看 SystemUI 的 `lastAppliedBlur`。
- 只读检查 21 个 SoC 热区及 `pm660_tz`，后者的两个被动温度点应各绑定 `cpufreq-cpu0`、`cpufreq-cpu6`。TSENS 不支持非零 `emul_temp`；不要在实机写入模拟温度。

## 修改服务时

把模块定义、安装路径、启动脚本、VINTF 实例和 SELinux 标签放在一起核对。若替换原厂库，还要检查 [`proprietary-files.txt`](proprietary-files.txt) 和 [Vendor 源码交付规则](https://github.com/PBEM00-ACK-7-3-project/proprietary_vendor_oppo_PBEM00/blob/lineage-24.0/CONTRIBUTING.md)，确认旧实现不会再次被安装。实机测试请说明具体操作和结果，例如分别记录外放和录音，而不只报告服务进程是否存在。
