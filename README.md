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
| 早期启动、挂载和设备权限 | [init 脚本](init/) · [fstab](init/fstab.qcom) · [设备节点规则](init/ueventd.qcom.rc) |
| 接口声明与访问控制 | [VINTF](manifest.xml) · [兼容性矩阵](compatibility_matrix.xml) · [SELinux](sepolicy/vendor/) |
| 资源覆盖与 OTA | [资源叠加](overlays/) · [releasetools](releasetools/) |

当前分支的接口声明分别是 [Audio Core V4](audio-aidl/audio_core_default.xml)、[Audio Effect V4](audio-aidl/audio_effect_factory.xml)、[Bluetooth Audio V6](audio-aidl/bluetooth_audio.xml) 和 [Light V3](lights/lights-default.xml)。迁移旧版实现时，请同时检查 [`audio-aidl/Android.bp`](audio-aidl/Android.bp) 的 NDK 依赖与对应服务的 VINTF 声明。版本一致只是构建和注册的前提，不能代替播放、录音或蓝牙通话测试。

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

## 修改服务时

把模块定义、安装路径、启动脚本、VINTF 实例和 SELinux 标签放在一起核对。若替换原厂库，还要检查 [`proprietary-files.txt`](proprietary-files.txt) 和 [Vendor 源码交付规则](https://github.com/PBEM00-ACK-7-3-project/proprietary_vendor_oppo_PBEM00/blob/lineage-24.0/CONTRIBUTING.md)，确认旧实现不会再次被安装。实机测试请说明具体操作和结果，例如分别记录外放和录音，而不只报告服务进程是否存在。
