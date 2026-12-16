# Core 与 Runtime 的独立验证

> **研究已挂起。** [归档索引](docs/RUNTIME_ARCHIVE.md)汇总五轮压测、设计进度和证据位置。最后验证的代码为 `3175d2e`。历史报告中的后续计划已暂停，保留独立分支供复核。

这个 Git 根提交取自主工作区的 Core 和当时的 Runtime 工作副本，包含尚未进入主分支历史的异构计算图。基线是优化前的计算图宿主。Core 保持冻结。工作负载只使用 CPU 和可控异步后端，生成的模块清单仅含 MahoCore 与 MahoRuntime。

## 运行

使用 Windows x64、Visual Studio 2022 C++ 工具链、CMake 3.25 或更新版本。对照工具使用 Python 3 标准库。命令均从本仓库根目录运行。

```powershell
cmake --preset runtime
cmake --build --preset runtime-release --parallel 6
ctest --preset runtime-release
cmake --build --preset runtime-debug --parallel 6
ctest --preset runtime-debug
cmake --build --preset runtime-shipping --parallel 6
```

Release 和 Debug 的三枚测试模块仅验证依赖排序、服务寿命、失败回滚和卸载。它们不包含业务逻辑，也不加入 Shipping。两个 Guard 用例专门验证测试框架遇到空选择和故意断言失败时会如实报告。

## 压力与计时

```powershell
New-Item -ItemType Directory -Force Saved
$bin = 'build/runtime/bin/Release'
& "$bin/MahoEngineContractTests.exe" Runtime.ComputePressure --pressure-long
& "$bin/MahoEngineContractTests.exe" Runtime.ComputeFairness --pressure-long
& "$bin/MahoRuntimeBench.exe" --workers=4 --capacity=64 --warmup=20 --samples=150 --out=Saved/samples.csv
python -B Tools/CompareRuntime.py --help
```

[设计与判据](docs/SCHEDULING_DESIGN.md)说明时间和内存的统计边界。压力用例注入取消、失败、晚到票据和换代，预期的拒绝与错误是对契约的测试。任何非预期状态、错误结果或重复交付都会使程序失败。独立微基准使用 Release 统计分配与耗时，测试程序和基准不随 Shipping 一起输出。

[实测报告与数据索引](docs/RUNTIME_BENCHMARK.md) 包含优化前后独立对照、回归结果、未消除的开销与复测步骤。

[第二轮归因](docs/DISPATCH_ATTRIBUTION.md) 分离空闲队列探测、通知、访问账本与图宿主开销。[第二轮前后对照](docs/RUNTIME_R2.md) 以 6079b07 为基线，记录端口存储复用后的分配、延迟、吞吐和压力结果。

[第三轮候选与三方复核](docs/RUNTIME_R3.md) 记录只读规划、同步转换和完整图的交叉验证。第三轮候选未采用，代码保留第二轮版本。

## Runtime 重设计

[从计算行为推导调度模型](docs/MAHO_SCHEDULING_MODEL.md)说明四元组的适用范围。[目标设计](docs/RUNTIME_REDESIGN.md)确定统一驱动、分域执行、异步完成和交付的边界。[行为验收规约](docs/RUNTIME_REDESIGN_ACCEPTANCE.md)列出手工推演、兼容要求和后续逐轮压测方法。已实施第 0、1 步，后续能力仍以设计标注为准。

[行为基线](docs/RUNTIME_BEHAVIOR.md)对应 21 项契约测试。[第四轮对照](docs/RUNTIME_R4.md)核对物理动作归属与退休。[第五轮对照](docs/RUNTIME_R5.md)记录固定内存收回及从改造前到最终版的独立复测。两轮均未证明普遍提速。
