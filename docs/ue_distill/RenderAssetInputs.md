# A0 渲染资产输入的独立边界

只读核对 UE 5.6.1 CL 44394996。下列 UE 路径相对 `Engine/Source/`。Maho 的对照基线为 `37c8a71`，导入源码路径相对 `Projects/DefaultGame/Plugins/ProjectImporter/Private/`。本文区分已有行为和建议验收项，未运行构建、导入或渲染。

## 从选择集得到依赖

- `Runtime/AssetRegistry/Public/AssetRegistry/IAssetRegistry.h:419–429,518–538` 的 `GetAssetByObjectPath` 查询描述，`GetDependencies` 接收标识符、依赖类别与查询条件。`Runtime/AssetRegistry/Private/AssetRegistryState.cpp:1544–1585` 的 `FAssetRegistryState::GetDependencies` 查找依赖节点后委托该节点收集边。找不到节点会返回失败，已登记但无匹配边可以成功返回空集合。调用方负责从所选根继续遍历。
- `Runtime/CoreUObject/Public/Misc/AssetRegistryInterface.h:70–126` 的 `EDependencyCategory`、`EDependencyProperty`、`EDependencyQuery` 区分包引用、管理关系和搜索名称。包引用的 Hard 表示装载先决条件，Game 表示游戏需要，两个维度可独立筛选。`Runtime/CoreUObject/Public/UObject/SoftObjectPath.h:303–326,465` 的 `FSoftObjectPath` 将路径与驻留状态分开。仅找已加载对象用 `ResolveObject`，加载由 `TryLoad` 或 `LoadAsync` 显式发起。

Maho 原生包由 Studio 生产。`ManifestParser.cpp:577–591,791–961` 读取实例到网格、有序材质槽、纹理角色与资源 ID 的关系。`ProjectImporterModule.cpp:161,239–255` 把校验置于上传之前。`WorldAssets.cpp:403–504` 的 `ValidateReferences` 从实例收集网格，却从全部材质收集纹理。若只处理选定实例，应先明示根集并沿实际绑定求闭包，分别记录共享资源和每条引用的拥有者、槽位及角色。包级完整性检查和子集提取各自报告范围。空引用、悬空必需引用、未选择和未驻留有不同含义。原生清单没有声明的 UE 软引用策略不能自行推断。

## 三角形角、顶点与材质段

- `Runtime/MeshDescription/Public/MeshDescription.h:608,765–781` 的 `GetTriangleVertexInstances` 返回三角形三个角使用的顶点实例。`GetVertexInstanceVertex` 找到几何顶点，`GetTrianglePolygonGroup` 找到多边形组。此处的顶点实例属于网格拓扑，和世界中摆放的实例分开。`Runtime/StaticMeshDescription/Public/StaticMeshAttributes.h:108–121,160–161` 把 UV、法线、切线、副切线符号、颜色附在顶点实例上，导入材质槽名附在组上。
- `Developer/MeshBuilder/Private/StaticMeshBuilder.cpp:1545–1605,1655–1718` 的 `BuildVertexBuffer` 先从组解析材质索引，再按角取属性，重合位置只提供去重候选，仍要比较构建顶点。`BuildCombinedSectionIndices:1806–1847` 合并各段索引，保留首索引、三角形数与顶点范围。`InitNaniteBuildInput:273–331` 也调用该构建路径。

Maho 的 `GlbLoader.h:1008–1056,1146–1161,1209–1264,1301–1331` 用原语材质槽选择子网格，按顶点流及索引重建三角形。非连续同槽原语可合并，且旧路径存在按原语序号补槽或越界回零的行为。应以源原语、角序、材质槽和实例绑定复核对应关系，不能用输出数组序号代替槽号。若原始法线、切线或槽位缺失，要能区分生成值与输入值。对相同位置的 UV 缝、硬边、镜像切线保留角差异。

## 纹理构建与采样

- `Runtime/Engine/Private/TextureDerivedData.cpp:858–875,1115–1168,1413–1444` 中 `FinalizeBuildSettingsForLayer` 决定每层的 sRGB 和 Alpha 通道保留策略，`GetTextureBuildSettings` 收集源色彩、Mip、覆盖率阈值及寻址选项。覆盖率缩放需要启用且阈值有效。`SerializeForKey:128–191,275–288,392–401` 与 `GetTextureDerivedDataKeySuffix:419–536` 说明影响派生字节的参数应参与构建身份，寻址参与条件取决于构建路径。
- `Runtime/Engine/Private/Rendering/StreamableTextureResource.cpp:123–138,279–309` 的构造函数从设备配置取过滤方式，从资源取各轴寻址，`RefreshSamplerStates` 据此创建采样器。构建期边界处理与运行期采样可共享参数，但两者的验收点不同。

Maho `ManifestParser.cpp:873–876,940–961,992,1058` 提供纹理声明、用途和材质裁剪阈值。`WorldAssets.cpp:594–640,732–746,887–890` 还在上传阶段按角色推导色彩空间并支持合成 ORM。独立分析时保留源声明、实际解释和推导依据。颜色解码只作用于颜色通道，法线和 ORM 保持线性。Alpha 通道存在、透明混合、材质裁剪和 Mip 覆盖率是不同事实。缺失的采样或构建元数据应显式标明来源或未知。

## 离屏独立验收建议

| 反例 | 直接观测 | 通过条件 |
|---|---|---|
| 两个实例共享网格，改绑一槽，另设未选择的材质 | 根、带类型 ID、引用边、选中资源清单 | 与手算闭包一致，资源去重而引用不丢。打乱无序声明不变，互换槽位可检测。重复 ID 和缺失必需引用指向原拥有者 |
| 三角形共位置但不同 UV、法线和切线符号，槽序 2、0、2 | 逐角属性、索引范围、原语至段和槽的映射 | 用独立源数组重建每个角和绑定。索引不越界、非空段完整覆盖、无重叠，无法解析的槽不静默落到其他材质 |
| 同字节作颜色与数据，透明边界和跨边界 UV | 源通道、色彩解释、Alpha 用途、寻址和过滤来源 | 检查颜色与线性读数、Alpha 不受颜色变换，区分未声明与显式值。Mip 覆盖率及真实采样结果留给对应下游阶段验证 |

以上检查可以从原生包和 CPU 数据开始，无需创建 GPU 资源。之后按同一资产身份复查派生资源、装配与采样，避免把输入检查通过当成下游已消费的证据。
