# PhysX CPU 源码构建的依赖边界

## 依赖与失败模型

令 S 为验证过的源码字节，A 为工具链、架构、动态 CRT、浮点模式和静态库约定，C 为构建变体。产物 B(S,A,C) 仅由物理后端私有消费。缓存命中要求三个条件同时相等。Release 和 Shipping 的 SDK 均选上游 release，Debug 选 debug。若复用同名不同 CRT 的库，链接可能遇到运行时或迭代器等级冲突。若让后端的消费者继承第三方宏，抽象层会依赖具体 SDK。若共享可写源码目录，不同构建可能互相覆盖配置头。

解压与首次校验成本随输入总字节量线性增长，编译耗时还受翻译单元依赖和并发度影响。热路径仅限模拟，不能在创建世界或每帧查询中下载、加载或重建 SDK。失败时不允许退化成无碰撞的后端，不以未验证的目录充当成功。SDK 所有对象应由私有实现创建和释放，资源须先于所属模块卸载。

## UE 5.6.1 CL 44394996

以下路径相对 Engine/Source。

- ThirdParty/zlib/zlib.Build.cs:14–27。外部模块声明系统头目录，按架构选择静态库。Runtime/NetworkReplayStreaming/HttpNetworkReplayStreaming/HttpNetworkReplayStreaming.Build.cs:26 将其作为私有静态依赖。
- Programs/UnrealBuildTool/Configuration/ModuleRules.cs:1599–1605。AddEngineThirdPartyPrivateStaticDependencies 在源码或单体链接条件下写 PrivateDependencyModuleNames。借鉴其私有依赖方向，不引入新的跨插件链接。

## NVIDIA PhysX 5.9.1

[官方发行](https://github.com/NVIDIA-Omniverse/PhysX/releases/tag/110.3-omni-and-physx-5.9.1) 对应提交 4f5f47733d72bc0966af6b1e469eb76acbae7d69。以下路径相对该版 [physx](https://github.com/NVIDIA-Omniverse/PhysX/tree/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx) 目录。

- include/foundation/PxPhysicsVersion.h:25–33 定义版本 5.9.1。README.md:3–6 与 [LICENSE.md](https://github.com/NVIDIA-Omniverse/PhysX/blob/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx/LICENSE.md) 对应 Apache-2.0。分发时随模块附许可。
- CMakeLists.txt:13,54–79,120–166,321–339,463–477。入口默认尝试 CUDA。CPU 构建须关闭 GPU 工程，静态 SDK 和动态 CRT 分别由 PX_GENERATE_STATIC_LIBRARIES 与 NV_USE_STATIC_WINCRT 控制，Debug 选 NV_USE_DEBUG_WINCRT。CPU 头文件与库都要使用 DISABLE_CUDA_PHYSX。
- source/compiler/cmake/CMakeLists.txt:51–56,95–102 强制修改配置集合并生成源码目录下的 include/PxConfig.h。隔离构建可避免配置污染和改写外部来源。其 windows/CMakeLists.txt:14–27,60–62,94–112 决定浮点选项、PX_PHYSX_STATIC_LIB 与诊断宏。静态消费者也须声明 PX_PHYSX_STATIC_LIB，见 include/common/PxPhysXCommonConfig.h:26,64 与 include/foundation/PxFoundationConfig.h:12。
- source/compiler/cmake/windows/PhysX.cmake:63–72 将低层对象合入静态核心。source/compiler/cmake/PhysX.cmake:402–405 与 PhysXExtensions.cmake:319–324 确认扩展依赖核心、PVD、Common、Foundation。CPU 后端无需车辆、示例或 GPU 工程。
