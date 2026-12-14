# Dango Music — Minecraft Bedrock 原生 3D 悬浮歌词

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)

在 Minecraft 基岩版（LeviLauncher 的 `preload-native` 模组加载方式）里实现的 **3D 悬浮歌词 + 本地音乐播放器**。
灵感来自 Java 版的 DangoMusic 项目（独立实现，未使用其源代码）。纯 C++ 原生实现，不依赖 OreUI，不修改游戏文件。

> 本模组的联网歌词查询功能仅供学习研究，默认可在设置中关闭。请遵守相关服务条款，仅用于播放您自己合法获得的音频文件。

## 功能

- **3D 悬浮歌词**：歌词随视角悬浮在世界中（billboard），7 种样式、7 种主题，可调字号 / 间距 / 停留 / 位置（近 / 标准 / 远）/ 辉光
- **同步**
  - 整句可调提前量（0~1000ms，菜单内实时调整）
  - 每首歌独立记住 ±0.1s 手动校准
  - 逐字高亮：优先使用平台 YRC 逐字数据，缺失时自动补充 KRC 逐字数据（可关闭联网）
  - 缺少歌词的歌曲：自动补充歌词文本 + 时间轴
- **本地播放器**
  - 支持 `mp3 / flac / m4a / ogg / wav / aac`，以及用户自备的 `.ncm` 文件
  - `.lrc` 歌词、`.zip` 压缩包自动解压导入
  - 列表分页、删除模式、重新扫描
- **歌词自动匹配**：为本地歌曲按歌名/歌手/时长匹配歌词与逐字时间轴（可在设置中关闭，不提供账号登录）
- **悬浮球菜单**：可拖动、点球开关菜单，触摸坐标自动校正
- **本地歌名识别**：后台按歌名/歌手/时长匹配，列表只显示歌名（结果缓存在 `title_cache.txt`）
- 自动读取 `data/music`、`data/lyrics.lrc` 等本地资源

## 安装

1. 手机安装 [LeviLauncher](https://github.com/LeviMC/LeviLauncher) 并导入 Minecraft 基岩版
2. 下载 release 里的 `DangoProbe-x.y.z.levipack`
3. LeviLauncher → 模组管理 → **安装本地模组** → 选择 levipack → 启用
4. 启动游戏，进世界后点一下屏幕，左上角出现悬浮球

> 游戏版本适配：
> - 已知版本（`1.26.62.1` / `1.26.66.1`）使用内置地址表直接挂钩
> - 未知/新版本（如 `1.26.70.3`，RTTI 已被剥离）自动启用**运行时内存扫描**定位相机，实现 3D 歌词
> - 完全无法定位时安全降级：播放器与菜单仍可用

## 导入音乐

系统不允许游戏读取手机公共音乐目录，请把歌曲放进模组自己的目录：

```
Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods/DangoProbe/data/music
```

游戏内「本地」页有 **📋 复制音乐文件夹路径** 按钮，粘贴到文件管理器即可打开该目录。
放好后点「重新扫描」。

支持的格式与说明见 `data/music/使用说明.txt`（安装包内置）。

## 构建

需要 Android NDK（r26+）、clang、链接 LeviLauncher 的 `libpreloader.so`：

```bash
bash build.sh /path/to/ndk
```

产物为 `libdangoprobe.so`（静态链接 libc++，避免游戏自带 libc++_shared 版本缺符号导致加载失败），与 `manifest.json`、`icon.png`、`data/` 一起打包成 `.levipack`。

## 更新日志

- **v6.9**：辉光移到歌词页；同步与位置移到调节页
- **v6.8**：歌词页拆分：间距/停留/字号/提前/联网歌词 移到新「调节」栏位
- **v6.7**：修复菜单关闭时窗口全局引用泄漏、后台歌名识别与重新扫描的数据竞争、信号保护改为线程局部、JNI 临时引用释放
- **v6.6**：新增「联网歌词」开关
- **v6.5**：移除登录残留代码与在线播放分支
- **v6.4 / v6.3**：移除登录页与 qrcodegen 依赖
- **v6.2 及更早**：26.70 运行时相机扫描、本地歌词匹配、逐字同步、歌名识别

## 已知限制

- 逐字歌词只有部分歌曲有数据（没有逐字源的歌只能按整行同步）
- 游戏无媒体读取权限，无法直接扫描手机「音乐」文件夹
- 部分系统（如 HONOR/Huawei）禁止第三方应用挂音频音效，EQ / 虚拟环绕不可用
- 退出世界自动暂停：未能找到可靠触发信号，暂不支持
- 游戏大版本更新后需要重新适配内部地址（相机构造函数 / vtable 偏移）

## 免责声明

本项目仅供学习交流，与 Mojang / Microsoft 及任何音乐平台无关。
歌词与音频数据的版权归各自权利人所有，请自行确保使用合法。
`ncm` 解密仅用于播放用户自己合法获得的文件。
联网歌词查询仅用于研究学习，可能随时失效或被移除；请勿用于商业用途。

## 致谢

- 灵感来源：[DangoMusic](https://github.com/Sorihiko/DangoMusic)（Sorihiko，GPL-3.0，Java 版模组）。
  本项目是**基岩版的独立 C++ 实现**，未使用其源代码。
- [LeviLauncher](https://github.com/LeviMC/LeviLauncher) 的 preload-native 模组框架

## 协议

本项目采用 **GNU General Public License v3.0** 协议，详见 [LICENSE](LICENSE)。
你可以自由使用、修改、再发布，但衍生作品必须同样以 GPL-3.0 开源。
