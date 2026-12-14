# UE 5.6 源码蒸馏 · 世界模拟与 3C

2026-12-14 · ME-02 设计依据。以下文件均相对于 `Engine/Source/Runtime/Engine/Private/`。只读核对源码，未运行 UE。各节区分源码事实与 Maho 可采用的约束。

## 1. 一次世界更新有明确的先后关系

- `LevelTick.cpp:1267,1511–1539,1593–1605,1635`，`UWorld::Tick` 接收时间增量，按物理前、开始、进行、结束、物理后分组推进。常规非暂停路径在物理后更新本地玩家的相机管理器，之后仍有更新工作。
- `PlayerController.cpp:2708–2727`，`APlayerController::ProcessPlayerInput` 建立输入组件栈，交给玩家输入系统处理。另见 `Components/CharacterMovementComponent.cpp:1598–1611`，`UCharacterMovementComponent::TickComponent` 在同步路径消费运动输入，异步路径把消费推迟到填充异步输入时。

**可迁移结论**　输入采集、消费与世界推进可以分开。一次运动输入应有唯一消费点，相机跟随需要读取已结算的角色位置。固定步长、输入归属哪一步、重复运行的误差标准由 Maho 单独约定，UE 的分组顺序本身不保证确定性。

## 2. 角色能否通过取决于运动路径和接触条件

- `Components/MovementComponent.cpp:558–586`，`UMovementComponent::SafeMoveUpdatedComponent` 检查移动开始时的穿透，成功解除后重试原位移。
- `Components/CharacterMovementComponent.cpp:5430–5502,7025,7375`，`UCharacterMovementComponent::MoveAlongFloor` 沿地面扫掠，处理撞击后仍有剩余位移，按条件尝试上台阶或沿表面滑动。`FindFloor` 和 `StepUp` 分别处理寻地与跨步。

**可迁移结论**　仅比较起点和终点会漏过途中薄墙。应能分辨起点穿透、途中受阻、支撑面丢失和成功跨步。命中时间比例、命中对象、法线及剩余位移让失败可追查。上述运动逻辑仍需要可查询的碰撞几何。

## 3. 镜头碰撞与目标遮挡需要分别验证

`GameFramework/SpringArmComponent.cpp:93,186–210`，`USpringArmComponent::UpdateDesiredArmLocation` 在启用探测且臂长非零时，从臂根到期望位置按指定通道扫球，忽略所属对象，保留未修正位置，并根据阻挡结果求镜头位置。

**可迁移结论**　保留期望机位、实际机位及阻挡原因。扫球只检查探头通过的空间，无法单独证明近裁剪面四角均安全，也不能证明玩家全身可见。近面几何侵入、目标采样点被遮挡需独立测量，缺少代理几何时应报告未知。

## 4. 投影可以在 CPU 完成，投影成功只回答部分问题

- `Camera/CameraComponent.cpp:416`，`UCameraComponent::GetCameraView` 产生视图描述。`Camera/CameraStackTypes.cpp:243–268`，`FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle` 接受视图、宽高比轴约束和限定视口，区分透视与正交投影。
- `SceneView.cpp:1523–1556`，`FSceneView::ProjectWorldToScreen` 通过世界点、视图投影矩阵和视口矩形计算屏幕位置，包含视口原点偏移。其布尔值取决于齐次 W 是否为正，未执行完整裁剪或遮挡测试。此处不读颜色或深度缓冲。

**可迁移结论**　模拟与显示共享视图参数和有效视口。投影有效、位于视锥内、几何视线畅通应分别报告。跨近面的体积需先裁剪再求投影范围，包围体投影只表示估计范围。几何采样不反映透明材质与最终像素。移植时核对 Maho 自身的坐标轴、矩阵乘法、深度区间和纵轴方向，避免直接照搬 UE 的变换顺序。
