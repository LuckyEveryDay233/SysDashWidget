# 第三方来源与许可说明

本文记录 SysDash 桌面监控组件开发中使用的参考来源和分发边界。下列参考材料不代表第三方为本项目背书。

## PCL-CE 内存管理流程参考

本项目的手动内存优化功能是独立 C++ 实现。开发参考了 PCL-CE v2.14.6 公开源码中内存优化的操作顺序与功能范围；未复制其源码、界面文案、图像或其他资源。

- 项目发行页：<https://github.com/PCL-Community/PCL-CE/releases/tag/v2.14.6>
- 内存服务流程参考：<https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/PCL.Core/App/Tools/MemSwapService.cs>
- 内存操作范围参考：<https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/PCL.Core/App/Tools/MemSwapWorks.cs>
- 仓库许可证文本：<https://github.com/PCL-Community/PCL-CE/blob/v2.14.6/LICENSE>

该版本根目录许可证对相应范围采用 Apache-2.0，部分目录另有自定义许可；本文提及的参考文件位于 `PCL.Core/` 范围。本项目的 MIT 许可证不适用于 PCL-CE 材料。若今后的分发包含 PCL-CE 的代码或其他受许可材料，发行方需依据实际材料重新核对适用许可证、NOTICE 和修改标记要求。

## SysDash 视觉参考

`Skins.zip` 与其中的 Rainmeter SysDash 皮肤仅作为布局和视觉风格参考。项目源码及便携发布包不应复制、打包或再分发该压缩包、皮肤代码、图像或字体资源，也不依赖 Rainmeter 运行时。SysDash 和 Rainmeter 名称用于描述参考对象，不表示与相关作者或项目存在关联。

## 本应用许可

项目自有源码与资源依照仓库根目录 `LICENSE` 中的 MIT 许可证提供。该许可证不覆盖本文件列出的外部项目或参考材料，也不授予对未随仓库分发素材的使用权。
