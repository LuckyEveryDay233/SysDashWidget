# 第三方来源与许可说明

本文列出 SysDashWidget 随源码或便携包分发的第三方改编代码和视觉参考边界。第三方项目不表示为本项目背书。

## PCL-CE v2.14.6 内存优化模块

`src/memory_optimizer.cpp` 和 `src/memory_optimizer.hpp` 是基于 PCL-CE v2.14.6 `PCL.Core` 内存优化实现改编的 C++ 模块。改编新增了 SysDashWidget 的进程间通信、提权 helper、结果校验及应用集成，并调整了 ABI 结构布局。

相关上游来源：

- [PCL-CE v2.14.6](https://github.com/PCL-Community/PCL-CE/releases/tag/v2.14.6)
- [MemSwapService.cs](https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/PCL.Core/App/Tools/MemSwapService.cs)
- [MemSwapWorks.cs](https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/PCL.Core/App/Tools/MemSwapWorks.cs)
- [上游 LICENSE](https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/LICENSE)

PCL-CE v2.14.6 将 `PCL.Core` 置于 Apache License 2.0 下。上面列出的两个改编文件依 Apache-2.0 分发；完整文本见仓库中的 `LICENSE-APACHE`。其余项目自有文件依根目录 `LICENSE` 中的 MIT License 分发。PCL-CE 的其他 NOTICE 条目涉及未随 SysDashWidget 分发的组件，因此未复制到本项目。

## Rainmeter SysDash 视觉参考

开发时曾参考 Rainmeter SysDash 的布局和视觉风格。没有将参考包、皮肤代码、图像、字体或插件复制到源码仓库或便携包中；项目不依赖 Rainmeter 运行时。Rainmeter 和 SysDash 名称仅用于识别参考对象，不表示与相关作者或项目存在关联。

## 本应用许可

MIT License 仅覆盖项目自有、未另行标注许可的文件；它不改变上面列出的 Apache-2.0 改编模块许可，也不覆盖未随本项目分发的外部参考素材。
