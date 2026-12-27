# SysDash 桌面监控组件

SysDash 是一款 Windows x64 原生桌面组件，用透明、轻量的方式显示 CPU、物理内存、GPU 和网络下载速率。它使用 Win32、Direct2D、DirectWrite 和 WIC，不依赖 Rainmeter、WebView、.NET 或后台服务。

当前便携版本为 v0.2.20。

## 功能

- 透明桌面组件，显示 CPU、RAM、GPU 和 NET 当前读数。
- RAM 显示实时已用容量与系统识别总量，均保留 1 位小数；已用量突出显示，总量和单位逐级缩小。
- 趋势柱、环形图和波形图三种图表；图表使用带时间戳的最近 12 秒采样并连续更新。
- 浅色模式、深色模式和跟随 Windows 应用颜色设置三种主题。
- NET 环形图按当前接收速率与活动物理网卡协商接收速率计算占比。这个比例反映本地网卡链路利用率，不代表运营商套餐带宽。
- 可选开机自启动、桌面固定、点击穿透、显示器选择、位置锚点和组件尺寸设置。
- 从 RAM 区域或托盘菜单手动触发内存优化。Windows 可能根据操作显示系统 UAC 授权提示。
- 设置保存在当前用户的 `%LOCALAPPDATA%\SysDashWidget\settings.json`。

## 使用

从 GitHub Releases 下载便携包，解压后运行 `SysDashWidget.exe`。程序不需要安装。设置可从系统托盘图标打开；启用开机自启动后，组件会在当前 Windows 用户登录时显示。

便携包包含 `SysDashWidget.exe`、`README.md`、`LICENSE`、`LICENSE-APACHE` 和 `THIRD_PARTY_NOTICES.md`。源码仓库不提交编译输出或发布包。

## 从源码构建

需要 Windows 10 版本 19045 或更新版本、Visual Studio 2022 C++ 桌面工具和 Windows SDK 10.0.26100.0。打开 PowerShell，在项目根目录运行：

```powershell
.\build.ps1 -Configuration Release
```

生成的程序位于 `build\x64\Release\SysDashWidget.exe`。如需重新编译：

```powershell
.\build.ps1 -Configuration Release -Clean
```

## 验证

运行无窗口验证脚本：

```powershell
.\verify.ps1 -Configuration Release
```

它会运行图表动画、网络显示、旧配置兼容、桌面层级、内存优化交互、设置导航与提交等诊断，并导出 PNG 预览到 `out\verification\`。诊断进程以隐藏方式运行，不显示普通组件窗口，也不改变前台焦点。验证不会执行实际内存优化或提权。

`performance.ps1` 可用于本机隐藏窗口性能测量。结果会受到机器状态影响，不应视为所有设备上的性能保证。

## 来源与许可证

除 `src/memory_optimizer.cpp` 和 `src/memory_optimizer.hpp` 外，项目自有代码与资源依照 MIT 许可证提供。内存优化模块基于 PCL-CE v2.14.6 的 Apache-2.0 代码改编，适用条款见 `LICENSE-APACHE`。项目也参考了 Rainmeter SysDash 的部分视觉布局；参考素材不包含在仓库或发行包中，也不会随本项目再分发。第三方来源及文件范围见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
