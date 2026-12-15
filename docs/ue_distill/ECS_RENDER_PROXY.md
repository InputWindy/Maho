# 渲染代理、列视图与帧寿命

## UE 5.6.1 现场核对

只读核对 CL 44394996，未运行 UE。下列路径相对 `Engine/Source/Runtime/`。

| 位置 | 直接观察 |
|---|---|
| `Engine/Public/PrimitiveSceneProxy.h:239–254,387–388,437–441` | 代理封装跨游戏线程使用的数据。静态元素在建立代理时产生，动态元素按视图收集。渲染线程不得解引用可由游戏线程修改的 UObject。 |
| `Renderer/Private/RendererScene.cpp:1373–1395,1424–1444` | 组件接口可建立代理，缺失时跳过。场景另建 PrimitiveSceneInfo，经渲染命令按序设置变换、创建渲染资源、添加到场景。 |
| 同文件 1556–1565、1601–1622 | 变换、包围盒和上一变换进入更新参数，批处理或直接排队交给渲染线程。更新命令不必持有整个组件。 |
| 同文件 2005–2039、6427–6446 | 解除组件与代理的连接后，按序执行场景移除和渲染资源销毁。删除代理和场景记录另有图任务，命中代理引用还需延迟清理。 |

这里的约束是生产者与消费线程不能同时访问可变的同一份业务数据。UE 允许二者时间重叠，因此专门维护渲染线程代理。若宿主明确串行分隔写与读，允许在只读阶段直接借用组件。取消写读间的先后约束就必须另建版本或保护读区间，单独原子交换列指针不能保护数据寿命。

## 其他一手资料

- [Unity Entities 结构变化](https://docs.unity.cn/Packages/com.unity.entities@1.0/manual/concepts-structural-changes.html)说明直接引用在结构变化时失效，结构操作需要前序任务先完成。[IJobChunk 的列访问](https://docs.unity.cn/Packages/com.unity.entities@1.0/manual/iterating-data-ijobchunk-implement.html)说明同块组件列的相同行号对应同一实体。读取两列须同时锁定这一结构前提。
- [Microsoft CRT 与 DLL 边界](https://learn.microsoft.com/en-us/cpp/c-runtime-library/potential-errors-passing-crt-objects-across-dll-boundaries?view=msvc-170)指出不同堆之间分配与释放错配会造成破坏。跨模块的非拥有视图没有释放权。含容器的环境对象即使外层按值返回，也要审查底层数组的分配者与释放者。

## 本地链路复核

以下行号以改动前的代码为准。

- `Plugins/World/GameWorld/Public/GameWorld/SceneStep3d.h:210–216,251–291` 的世界任务等待先于最终提交。`Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp:2991–3029` 只在没有步失败时构建渲染帧，并等待最后提交任务。此前的 `Plugins/World/SceneMirror/Private/SceneMirrorModule.cpp:220–286` 把逐行复制任务放在模拟步内部，即使最终不绘制也会为每步生成整份画面数据。
- `Plugins/Rendering/Render/Private/RenderModule.cpp:1457–1499,1515–1525,1556–1572` 在宿主线程建立各阶段，提交任务读取所有通道的命令句柄。等待提交任务约束 CPU 消费阶段。下一轮环槽准入另由 BeginFrameSlot 控制，提交返回不证明 GPU 已用完资源。
- `Plugins/World/ECS/Public/ECS/IECS.h:22–24,111–148` 将结构变化限制在任务静止边界，列视图只借到下一次结构变化。`Plugins/World/ECS/Private/ArchetypeStorage.cpp:433–467` 的尾行补洞会更换该位置的实体。994–1038 的查询会整理共享键并补充缓存，查询只读组件也不意味着可以并发收集。146–154 的块数上界会遍历全部原型。
- `Plugins/World/GameWorld/Private/GameWorldModule.cpp:412–430` 直接替换当前注册表指针，外部表的寿命归持有者。渲染侧不能自动防止外部代码越过宿主边界直接替换或销毁表。`Plugins/World/GameWorld/Public/GameWorld/SceneProxyTypes.h:90` 的 FRenderProxy 仅标识空间代理用途，材质和网格身份属于 FMeshRenderComponent。
