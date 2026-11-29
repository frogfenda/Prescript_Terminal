目前还在工程阶段，大部分功能已经实现，代码和硬件可能还会有大规模改动，更详细的复刻文档在项目正式完成后会被添加。

配套 Flutter 手机客户端现已迁移到独立项目 `Prescript_Terminal_Mobile`，本仓库只保留固件、嵌入式 WebBLE 页面和硬件资源。

当前硬件使用 PN532 HSU 与外挂 SPI NOR。默认环境为 `esp32-s3`，构建：`pio run`。

- PN532：UART0，115200/8N1；GPIO43/TX 接模块 RX，GPIO44/RX 接模块 TX。模块上电前选择 HSU 模式。保留原有 Prescript 指令头、命令队列与休眠/唤醒流程。
- Flash：SPI3，CS=42、CLK=41、MISO=39、MOSI=40；支持 W25Q64（8 MiB）和 W25Q128（16 MiB），按 JEDEC 和实际容量注册外部分区。
- FAT 使用 ESP-IDF 磨损均衡层，设备文件访问与 USB MSC 共用同一组逻辑扇区，所有权互斥。按住侧键启动 USB 磁盘模式，可访问 `/Resources` 和 `/Update`；挂载失败不会自动格式化。
- 背光在优先级 101 的全局构造入口关闭并锁低，早于 Arduino、NVS 和 USB 初始化；显示输出关闭时先写黑帧，开启输出并等待200ms扫描稳定后才解锁点亮。内部 OTA、LittleFS、邮箱和身份分区的偏移保持上游布局。

开机动画用[矢量图元](assets/boot/reference/emblem-fit-closed.svg)重建食指徽记：松散红绳从两侧牵入，左右月弧接续点亮，手指与蓝花从暗处浮现，亮度升至两倍峰值后柔和回落，约4秒后定格。红绳在月弧侧面分散落点并逐段退场，线条按设备像素补偿；两侧保留指令终端与食指主题文字。启动服务就绪后，徽记用250毫秒淡出，菜单约1.18秒完成入场：框线从内部随机点向两端生长，两根红绳各自从1–3个随机点延伸合拢，绘制先快后缓；框线绘制约50%时各行文字就以随机时差和速度浮现，三角形与矩形块闭合后填充。1.5秒仅为上限，转动编码器可立即结束入场。可直接打开[徽记段网页预览](assets/boot/preview.html)。
寓意来自[食指的织机与指令传递设定](https://limbuscompany.wiki.gg/wiki/Prescript)；视觉研究参考了
[Ganesha Revananta 的 Limbus 动效作品](https://revanantadesign.com/)。月牙使用正圆弧，手指、花瓣使用独立矢量路径，
使用算法高斯光晕和4倍抗锯齿，全程使用同一套几何，不读取、裁切或切换原位图。源图与时序见[说明](assets/boot/README.md)。
动画按真实时间播放并跟随屏幕TE，先完成运动，再初始化文件系统和蓝牙，避免开机IO造成长帧；
服务准备期间保持新矢量徽记，准备完毕直接进入主菜单；更新界面可以接管。所有缩放保持比例，发光区域留有完整余量。
功放从最早初始化入口保持关闭，I2S绑定引脚、清空DMA并输出静音20ms后才开启，避免开机时先放大未稳定的信号。
播放使用固件内置的256色、逐行压缩帧，无额外整屏缓冲；定格画面也是同源生成帧。
修改矢量或时序后，运行 `node scripts/render_boot_animation.mjs <输出目录>`，
再运行 `python scripts/pack_boot_animation.py <输出目录>`；正常固件构建直接使用生成的头文件。

NFC 随机指令卡使用以下文本格式（实际换行，每行一条完整请求）：

```text
NFC.RANDOM
PUSH.TEXT:请喝一杯水。
PUSH.TEXT:请站起来活动一分钟。
PUSH.TEXT:向身边的人说声谢谢。
```

每次靠近随机选择一行，通过原命令框架显示；持续贴卡只触发一次，连续三次寻卡未发现卡片后允许再次触发。
抽取允许重复，正文内换行使用协议转义 `\n`。设备休眠时先用按键唤醒。
未带 `NFC.RANDOM` 标记的卡继续按原顺序执行全部请求。
当前 MIFARE Classic 扫描数据块4～62（跳过密钥块），共720字节；NTAG/Ultralight最多扫描页4～63，
仍受卡片实际容量限制。随机卡标记和各行请求头也占容量，单行请求最多511字节；UTF-8常见汉字通常占3字节。
<n>It's a pre-release version,extermely unstable.Most functions are fullfilled rn yet the project might stil undergo some major changes either codes or hardware.
A more detailed readme will be added once the project is fully compeleted.<n>
