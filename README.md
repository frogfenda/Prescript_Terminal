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
每轮中每行各抽一次，成功入队后计数，抽完再开始下一轮。设备在本次开机期间分别记住最近 16 张随机卡的进度；改写指令列表后重新开始。正文内换行使用协议转义 `\n`。设备休眠时先用按键唤醒。
普通多行卡会在一次读卡中按顺序提交全部请求。`NFC.SEQUENCE` 则每次触碰只提交一行。
当前 MIFARE Classic 扫描数据块4～62（跳过密钥块），共720字节；NTAG/Ultralight最多扫描页4～63，
仍受卡片实际容量限制。模式标记和各行请求头也占容量，单行请求最多511字节；UTF-8常见汉字通常占3字节。

### 用户引导媒体命令

`MEDIA` 使用蓝牙与 NFC 共用的行协议。可以把下面的命令写入 NFC 卡，也可以通过已配对的 BLE 客户端发送同一行。卡里只保存命令和路径，媒体文件保存在终端。

| 命令示例 | 行为 |
| --- | --- |
| `MEDIA.IMAGE:rom/boot` | 显示固件内置的终端徽记 |
| `MEDIA.IMAGE:little/common/standby.bin` | 显示 LittleFS 的全屏待机图 |
| `MEDIA.IMAGE:fat/coin/images/heads.bin` | 居中显示外部 Flash 上已有的硬币图片 |
| `MEDIA.AUDIO:little/guide/ready.wav:ONCE` | 播放一次提示音，省略模式也是单次播放 |
| `MEDIA.AUDIO:fat/sea/audio/rain.wav:LOOP` | 循环播放，直到收到停止或新的音频命令 |
| `MEDIA.ANIM:rom/boot` | 显示“接收指令”，加载并播放内置动画，结束后返回原页面 |
| `MEDIA.ANIM:fat/guide/intro.gif:little/guide/ready.wav` | 播放外部 GIF，可选的第二个路径指定伴音 |
| `MEDIA.ANIM:fat/guide/character3.gif:fat/guide/green-dj.wav:LOOP` | 配乐播放一次，动图重复播放，音乐结束时返回原页面。提前离开会停止伴音。 |
| `MEDIA.STOP` | 关闭引导画面并停止引导音频 |

`fat/` 对应外部 Flash 的 `/Resources/`，`little/` 对应内部 LittleFS 根目录。自备 GIF 放入表中对应的位置即可；`ready.wav` 已放入项目的 `data/guide/`，需要设备安装含此文件的 LittleFS 镜像。WAV 使用单声道、44100 Hz、16 位 PCM。GIF 画布最大为 428 × 142 像素，按原尺寸居中；`MEDIA.IMAGE` 也可以显示 GIF 的第一帧。无头 RGB565 图片支持现有全屏待机图格式和不超过 142 × 142 的正方形资源格式。

轻按旋钮可离开画面。伴音随动画结束、被替换或离开而停止。单独发起的音频可在切换引导画面后继续播放。临时静音构建仍显示图像和动画，带音频的有效命令返回 `MUTED`。

下面是一张按三次推进的引导卡，卡内使用真实换行。第三步之后再碰一次回到第一步。进度按卡片 UID 分开，设备在本次开机期间记住最近使用的 16 张顺序卡。指令入队成功才推进，持续贴卡只算一次。把首行换成 `NFC.RANDOM` 即可每轮按随机顺序触发这三条指令。

```text
NFC.SEQUENCE
MEDIA.IMAGE:rom/boot
MEDIA.ANIM:rom/boot:little/guide/ready.wav
PUSH.TEXT:请短按旋钮，查看下一步提示。
```

#### FAT 引导素材

将 `guide-fat.zip` 解压至外部 FAT 根目录。角色动画为 `character1.gif`、`character3.gif` 和 `character4.gif`，例如 `MEDIA.ANIM:fat/guide/character1.gif`。两段配乐分别使用 `MEDIA.AUDIO:fat/guide/bangyou.wav` 和 `MEDIA.AUDIO:fat/guide/green-dj.wav` 播放。

<n>It's a pre-release version,extermely unstable.Most functions are fullfilled rn yet the project might stil undergo some major changes either codes or hardware.
A more detailed readme will be added once the project is fully compeleted.<n>
