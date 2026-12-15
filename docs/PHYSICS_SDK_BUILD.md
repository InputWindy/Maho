# PhysX 构建契约

[依赖模型与源码核对](ue_distill/PHYSICS_SDK_BUILD.md)给出版本与 ABI 依据。

- Plugins/Physics/PhysicsPhysX/Private/PhysXSDK.cmake 提供 maho_link_physx_sdk(PhysicsPhysX)。调用目标独享头、宏、库和构建依赖。SDK 的生成器、缓存、自动生成头和输出目录与引擎分离。外部输入只读，临时文件全部归构建缓存所有。SDK 产物不进版本控制。
- MAHO_PHYSX_ARCHIVE 可指向离线官方归档，默认从上游获取。固定来源与 SHA-256，校验失败阻止构建。MAHO_PHYSX_CACHE 可指向受信任、可写的短路径本地缓存，适合多个检出共享。构建锁保护下载和写入。同版本、配置、工具链与平台可复用产物，不允许把来源不明的预编译库当作缓存。
- Windows x64，VS 2022 v143，动态 CRT，CPU 静态库。Debug 使用 debug 与 /MDd，Release 和 Shipping 使用 release 与 /MD。明确选择精确浮点、静态导入、无 CUDA，保留上游编译规范。SDK 独立构建，绝不将上游项目的编译选项传播给插件。后端只链接必要库。许可证随模块部署。
- 验收检查来源校验、离线缓存、不同变体、同一缓存复用、依赖方向和插件实际载入。SDK 可构建不代表后端功能已验证，后端仍须真实场景步进及释放回归。

## 复用与恢复

首次构建后端时，驱动按 [5.9.1 官方 tag](https://codeload.github.com/NVIDIA-Omniverse/PhysX/tar.gz/refs/tags/110.3-omni-and-physx-5.9.1) 下载原始 tar.gz。可提前保存同一归档，离线配置例如

```powershell
cmake --preset runtime -DMAHO_PHYSX_ARCHIVE=./build/pxtag.tar.gz -DMAHO_PHYSX_CACHE=./build/sdk
cmake --build --preset runtime-release
```

- 归档 SHA-256 为 `7e58606bf7caeca900a43e2dd4b90337d258b0bddfd9af0a7365f79967905837`。先校验再解压，网络未完成保留为 .part，下轮重试。错误归档拒绝，即使已有构建缓存。上游重新打包时须重新审查，不能自动改摘要。
- 解压范围为 physx 下的 CMakeLists.txt、README.md、LICENSE.md 和 buildtools、include、source、pvdruntime、pvddom。按相对路径排序，对每个文件以十六进制小写 SHA-256、两个空格、相对路径和 LF 拼接，再做 SHA-256。1 934 项的结果为 `943735e043487614f2f0c812c618fbe782e06400340735ce7d4aee2d45ac62b6`。每次检查来源，排除上游配置生成的 include/PxConfig.h。新源完整验证后才移入构建目录。
- 默认缓存在当前构建树的 px 下。不同检出可指定同一受信任本地目录，共享脚本串行锁和相同工具链的产物。按固定提交前缀、MSVC 工具集、Windows SDK 分目录，按 SDK 配置区分完成标记。两个集成脚本或 CMake 版本改变时重新调用上游配置和构建。构建错误不会生成新标记。缓存不提供对恶意篡改二进制文件的防护，目录损坏或迁移时应选择新路径重建。VS 2022 的中间文件还要在缓存键目录下追加百余字符，深层检出应使用短缓存路径。
- VS 与 Ninja Multi-Config 均由同一 VS 2022 子构建生成 SDK。Ninja 须在已初始化的 x64 开发命令环境运行。上游按项目启用 /MP，外层只并发一个 SDK 项目。插件的私有搜索目录按构建变体选择，不把共享库文件登记为 Ninja 可清理的生成物。后端构建后将原始许可复制为同目录 PhysX-LICENSE.md，分发时一同保留。

## 本地验证

Windows x64，CMake 4.4.2，VS 2022 工具集 14.44.35207 和 Windows SDK 10.0.26100.0。独立验证工程只放在构建目录，链接同一私有集成入口。VS 与 Ninja Multi-Config 各自 Debug、Release、Shipping 生成的动态库均实际载入，成功创建 Foundation、Physics，初始化并关闭 Extensions，按逆序释放。另在默认缓存路径用原始归档从零生成 Release。七份许可证均与上游原件逐字节一致，未见编译告警或错误，Release 探针依赖仅有系统和 CRT。六个 Release 静态库合计约 153 MiB，此为磁盘占用。

错误重打包的输入在热缓存下被拒绝。切回原始归档，连续七次直接执行 Release 缓存检查，记录 1012、973、976、986、934、1014、1068 ms，含独立进程启动与完整源码核对，未重编 SDK。这是构建时间，未测世界步成本。最终插件的真实接口、依赖、物理结果和卸载由集成回归另验。
