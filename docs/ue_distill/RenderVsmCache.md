# 虚拟阴影页的投影身份、滚动和失效

只读核实 UE 5.6.1 CL 44394996。以下路径从 Engine/ 起算，R 表示 Source/Runtime/Renderer/Private/VirtualShadowMaps/，V 表示 Shaders/Private/VirtualShadowMaps/。与[阴影接收](RenderShadowReception.md)、[投射集合](RenderShadowCasters.md)和[覆盖反馈](RenderShadowCoverage.md)合读。

## 能重用什么

- R/VirtualShadowMapCacheManager.cpp:318–348 逐灯检验光方向、起始绝对级和强制失效。接收区域掩码模式改变也会使以前不完整的页面失效。上帧无有效绘制时走无缓存路径。灯槽或一个临时投影编号相等不足以证明可复用。
- 同文件 186–255 的 UpdateClipmapLevel 保存上一组 HZB 信息，按级核对上次实际绘制、整页平移许可、深度中心移动量、深度半径和顶点偏移阈值。UE 检查中心差的绝对值加该级半径是否超出旧深度半径的九成。有效时固定旧深度中心与范围，将页空间位置差交给 UpdateNextData。无效时以新范围建立投影。仅平移 XY 后以新 Z 解读旧值会产生错误的遮挡深度。
- V/VirtualShadowMapPhysicalPageManagement.usf:155–219 的 UpdatePhysicalPageAddresses 逐物理页查旧虚拟编号到新编号的映射。旧页坐标加有符号整页偏移，检查目标范围后更新所有者；越界或没有对应投影则清有效标志。保留的页面还要接收旧请求表上的失效位。227–305 的 UpdatePhysicalPages 再按本帧请求与缓存状态处理。物理槽分配、地址有效、内容已绘制和可用于当前帧是不同条件。

## 变化发生在何时

R/VirtualShadowMapCacheManager.cpp:1709–1718、1836–1839 处理删除的灯。1842–1891 的 PreSceneUpdate 在旧数据仍可读时收集删除、变换以及持续变化的投射物，1993–2012 再对新增及更新后的范围调用 ProcessInvalidations。只取移动后的盒会遗漏旧投影，删除也不能只靠当帧遍历发现。这里需要保留空间更新前后的身份与边界。该文件 1671–1701、1781–1805 将收集的实例区间送往设备失效通道。

## 对接约束与验证

Maho 的 GPAG 当前切面及 TEX8 映射会独立改变覆盖。复用依赖至少包含场景会话、灯身份与代次、级别及投影基准、投射几何和材质绑定修订、使用过的遮罩请求与命中映射。即使先前 Alpha 未通过，细页到达也可能使遮罩变为遮挡。缓存命中时应有独立的驻留依赖维护，不应伪造本帧实际采样计数。无法证明依赖仍有效的区域应重新绘制。这里是本引擎的附加契约，未从 UE 推导出相同的 VT 反馈实现。

无跨帧复用时，每图从空映射开始并重绘全部已分配页。借用的图句柄随槽退役，提交被拒或结果有故障时不能推进历史。复用验收以同一输入下重绘结果为参照，分别验证静止、跨页平移、换镜、光向变化、增删、旧新投影并集、几何细化、遮罩高层驱逐与重装、在途槽及拒交重录。若页级 HZB 参与剔除，还须有对应历史页表及投影基准，见 R/VirtualShadowMapArray.cpp:3298–3335。
