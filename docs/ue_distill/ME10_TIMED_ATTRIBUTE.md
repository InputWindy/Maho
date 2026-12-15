# ME-10　单层计时、永久写入与持续项的复核

在[效果全链路走读](ME10_EFFECTS.md)基础上，只读复核 UE 5.6.1 CL 44394996，版本见 `Engine/Build/Build.version:1–10`。下列文件相对 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/`。以下为静态走读，未运行 UE。

| 源码 | 直接观察 | 需要独立决定的部分 |
|---|---|---|
| `Private/GameplayEffectAggregator.cpp:76–98,135–160,216–229`，`EvaluateWithBase`、`AddMod`、`RemoveModsWithActiveHandle`、`SumMods` | 同单位加数与独立连乘可分别归约。修饰项带活跃句柄，删除时可用末项补洞 | 重放要求稳定的数值顺序，不能依赖交换删除后的物理顺序 |
| `Private/GameplayEffectTypes.cpp:105–130`，`ComputeStackedModifierMagnitude` | 层数放大时先减偏置，乘层数，再加回偏置 | 两个 0.5 的独立连乘等于 0.25。将单个独立乘项的幅值按两层、零偏置放大却得到 1 |
| `Private/GameplayEffect.cpp:3507–3531,4030–4055,4057–4098`，`FindStackableActiveGameplayEffect`、`ApplyGameplayEffectSpec` | 按目标聚合时比较定义，按来源聚合时还查发起者。已满才进入溢出处理，成功叠加会替换原 Spec，刷新时长与重置周期分别判定 | 若每层独立捕获、独立截止，就需要保留各层，不能只覆盖整组载荷 |
| `Public/GameplayEffect.h:675–707` 和 `Private/GameplayEffect.cpp:5060–5147`，`CheckDuration` | 截止会重查当前时长。清整栈、减一并刷新、只刷新三个策略均针对共享时间。退出前能执行同刻末次周期，再检查是否已被回调移除 | 每层独立截止是本引擎的选择。整数步可直接比较到点相等，并将所有旧周期排到到期前 |
| `Private/GameplayEffect.cpp:4312–4326,4660–4666`，`AddActiveGameplayEffectGrantedTagsAndModifiers` 及撤销路径 | 常规聚合器挂载分支只处理无周期项，撤销时按句柄删除 | 同一业务若需周期与持续贡献，应有两个独立载荷。给同一个数值自动走两条写入路径会重复施加 |
