> **适配 OpenHarmony 分支**：`OpenHarmony_MobileOS_7.0.2`  
> **该分支最后提交记录（manifest）**：`b21c1592fa97449910393f232cb33e11964c0075`（2026-12-10，`init OpenHarmony_MobileOS_7.0.2`）

# Linux 6.6 msm8916-mainline（OpenHarmony 7 / Lenovo wt86528 适配）

本仓库是 Lenovo K31-T3 / A6010（Wingtech WT86528，Qualcomm MSM8916）使用的 Linux 6.6
内核源码树，对应 OpenHarmony 源码树路径：

```text
kernel/linux/msm8916-6.6
```

源码基于 msm8916-mainline `msm8916/6.6` 分支，合入了 OpenHarmony 7 所需内核驱动/
接口以及 wt86528 板级支持。

## 主要特性

- OpenHarmony 7 内核驱动与接口：`access_tokenid`、HCK、hyperhold、HMDFS/EPFS/
  sharefs、hilog/hisysevent/blackbox、auth_ctl、code_sign/fs-verity、ucollection、
  memory_security 等
- MSM8916 / wt86528 板级支持：MSM8916 SMP（ACC/APCS + SCM）、QDSP6/APR、QRTR/
  MEMSHARE、PM8916 BMS-VM、PM8916 LBC 线性充电器、VADC VBAT、EDT FT5x06 触摸屏及
  底部按键、MIPI DSI 面板、WLAN/蓝牙、CAMSS 相机、ChipIdea USB/串口等
- PM8916 BMS-VM 电量平滑：基于 OCV 容量表和周期滤波/限速，避免电压瞬变造成电量
  百分比大幅跳变
- 保留 mainline DRM/MSM 显示路径，配合 Mesa freedreno 预置库使用

## 在完整 OpenHarmony 源码树中使用

1. 将本仓库放到 OpenHarmony 源码树的 `kernel/linux/msm8916-6.6`。
2. 同时准备配套仓库到对应路径：

   | 仓库 | 源码树路径 |
   | --- | --- |
   | [device_board_lenovo_wt86528](https://github.com/kabiuo/device_board_lenovo_wt86528) | `device/board/lenovo/wt86528` |
   | [device_soc_qualcomm](https://github.com/kabiuo/device_soc_qualcomm) | `device/soc/qualcomm` |
   | [vendor_lenovo_wt86528](https://github.com/kabiuo/vendor_lenovo_wt86528) | `vendor/lenovo/wt86528` |

3. `device/board/lenovo/wt86528/kernel/build_kernel.sh` 会在产品构建时复制本内核树到
   `out/kernel/src_tmp/linux-6.6`，合并 `arch/arm64/configs/msm8916_defconfig` 与板级
   `arm64_ohos.config`，应用 HDF/板级补丁，并编译 `Image`、`Image.gz` 和
   `msm8916-wingtech-wt86528.dtb`。
4. 在 OpenHarmony 根目录执行产品构建：

   ```sh
   ./build.sh --product-name wt86528 --target-cpu arm64 --build-type release
   ```

   构建完成后 boot 镜像位于 `out/wt86528/packages/phone/images/`：
   `boot_ohos.img`、`boot_linux.img` 和 `bootfiles.tar.gz`。

如需手动增量编译，可参考 `device/board/lenovo/wt86528/kernel/build_kernel.sh` 中的
工具链、`O=` 输出目录和环境变量设置。

## 重要说明

- 本仓库是完整内核源码树，不包含 OpenHarmony 的 `out/` 构建产物。
- 若用上游纯净 msm8916-mainline 树替换本仓库，请先处理
  [vendor_lenovo_wt86528](https://github.com/kabiuo/vendor_lenovo_wt86528) 中
  `patchs/README.md` 列出的必要补丁，并确认板级 DTS/驱动已适配；当前仓库为已合入
  适配改动的版本。
- 内核主体许可证为 GPL-2.0-only，具体以各文件 SPDX 标识及根目录 `COPYING` 为准。
