# ME-03 / 02　世界坐标、局部变换与连续平移

核对 UE 5.6.1 CL 44394996 与 Maho `2c509f0`。下文 UE 路径相对 `Engine/Source/Runtime/`，Maho 分区路径相对 `Plugins/World/WorldPartition/`。仅引用机制，Maho 沿用米、右手系、+Y 向上、默认朝 −Z 和列向量（[模拟约定](../ME02_WORLD_SIMULATION.md)）。

## 绝对位置与相对原点

- UE `Core/Public/Math/MathFwd.h:47–49,60–62,73–75` 区分双精度世界向量和单精度向量。`Core/Public/Misc/LargeWorldRenderPosition.h:23–42,66–82` 以最近的平铺中心分解位置，再计算余量。`Core/Private/Misc/LargeWorldRenderPosition.cpp:63–83` 先在双精度域消去原点，再收窄相对矩阵。中心平铺与向下取整的分区归属有半格差异。
- Maho `Public/WorldPartition/WorldPartitionTypes.h:37–42,153–165,594–618` 已有 16,384 米平铺、8,192 米相对偏移参考值和 `FWorldOriginState`。复用双精度相减后一次收窄。按最近舍入，在绝对值不超过 8,192 米时，单轴收窄误差可保守界定为 2⁻¹¹ 米，另计源坐标与双精度运算误差。更远的位置必须重新核对精度预算。把已失去低位的单精度绝对坐标提升为双精度无法恢复细节。
- UE `Engine/Private/World.cpp:7743–7786,7824–7837` 同原点直接返回，迁移时向旧相对位置施加旧原点减新原点，最后更新原点并广播。Maho `Private/WorldPartitionService.cpp:845–876` 发布的 Delta 是新减旧，保持世界位置时相对值应减 Delta。基线 `WorldPartitionTypes.h:847` 注释的加法与实际转换矛盾。连续迁移宜从绝对值按新原点重算，避免单精度累积。`Private/WorldOriginTracker.cpp:15–23,49–71` 超过阈值再向下吸附。当阈值小于步长，吸附后可能仍是旧原点，需区分真正迁移与无变化。

## 分区和局部变换

- UE `Engine/Public/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.h:97–130` 扣除网格原点后按格长缩放，加有限网格的半宽并向下取整，范围量化处理两个端点。`Engine/Public/WorldPartition/WorldPartitionEditorSpatialHash.h:81–90,117–118` 逐轴量化 XYZ。Maho `Private/SpatialHash.cpp:13–33,65–77` 旧索引使用 XY，极端输入饱和，`WorldPartitionTypes.h:461–480` 的网格原点独立于模拟相对原点。保持旧键含义。无界三维键按轴取 floor((位置−格网原点)/格长)，负数不能截向零。先检查有限性、正格长和表示范围，超界不可静默合并到边缘格。半开格拥有单点，闭盒最大端点恰在边界时也需保留其归属格。
- UE `Core/Public/Math/TransformNonVectorized.h:1423–1459` 位置先缩放再旋转再平移，方向向量省掉平移，逆变换先去平移。Maho `Plugins/Foundation/Math/Public/Math/IMath.h:338–347,642–652` 与 `Plugins/World/GameWorld/Public/GameWorld/WorldObjects.h:19–40` 已有相应的局部数学和不含剪切的层级约定。远距离资产的绝对平移须独立保留双精度。逆变换要说明零尺度的失败语义。
- UE `Core/Public/Math/Box.h:868–915` 对盒心施加仿射变换，对半径按线性部分逐项取绝对值再累加。换用列向量时有 c′ = Lc + t、e′ = |L|e。可用八角逐点变换作参照。UE `Experimental/Chaos/Public/Chaos/AABB.h:476–481` 的 `GrowByVector` 以位移各轴的负部分扩展最小端、正部分扩展最大端，`GeometryParticles.h:464–471` 用于连续平移包围盒。固定姿态直线运动时等价于起止盒的并包围盒，可覆盖中间格。斜向运动会多收候选，旋转或变形需另行界定，实际命中与时间仍需窄相检测。

三轴变换、单盒平移范围、格范围端点计算均为 O(1) 时间与 O(1) 暂存。按一个原点转换 N 个位置为 O(N)。若枚举整个范围，代价将随三轴格数乘积增长。应分别测转换、候选访问和输出，先检查端点相减与乘积溢出，避免把空域扫描计入单次换算。
