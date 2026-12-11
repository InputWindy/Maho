# 骨骼网格导入 + Socket 挂点 + SkinnedMesh 组件装配 —— UE 5.6 工业实现蒸馏报告

> **用途**：为自研 C++20 引擎 Maho 设计 P0 角色管线（导入 → 骨骼 → 蒙皮 → Socket → 组件装配 → 一帧求值顺序）。
> **语料库（只读，绝对未写入）**：
> - `<UE_ROOT>\Engine\Source`（下称 `Source/`）
> - `<UE_ROOT>\Engine\Plugins`（下称 `Plugins/`）
> - `<UE_ROOT>\Engine\Shaders`（下称 `Shaders/`）
>
> **方法**：`glob` 定位模块 → 带路径限定的 `grep` 定位符号 → `read` 分段精读。全部结论均来自实际读到的行；**读不到的一律写「未找到」**，不做训练记忆补全。
> **注意**：本机 `Engine/Source` 是**带本地修改的 UE 5.6 分支**，部分文件带有非主干的本地注释（例如 `SkeletalMeshComponent.cpp:2159-2165`、`3352-3355`）。凡引用此类文件，语义仍以 UE 主干逻辑为准，但**行号只对本机这份语料有效**。
> **Maho 侧只读文件**：`Plugins/Gameplay/Animation/Public/Animation/{AnimationTypes.h,GpuSkinningTypes.h,IAnimation.h}`、`Plugins/World/Components/Public/Components/StandardComponents.h`、`Plugins/World/Physics/Public/Physics/IPhysics.h`、`Plugins/Editor/AssimpImporter/Public/AssimpImporter/IAssimpImporter.h`。本报告是唯一落盘产物，Maho 其它文件零改动。

---

## 问卷前提的三处更正（先读这一节，否则后面会找不存在的符号）

调研题面里有 3 个**在 UE 5.6 中不存在**的符号。为避免后续按错误名字去设计接口，先钉死：

| 题面假设 | 5.6 实际情况 | 证据 |
|---|---|---|
| 存在 `FFbxMainImport` / `FFbxSkinningImport` 类 | **不存在**。FBX 导入只有**一个** `UnFbx::FFbxImporter` 类，按功能拆成多个 `.cpp` **分部实现**：`FbxMainImport.cpp`（场景/选项）、`FbxSkeletalMeshImport.cpp`（骨骼 + 蒙皮 + 几何）、`FbxStaticMeshImport.cpp`、`FbxMaterialImport.cpp`、`FbxLightImport.cpp`、`FbxCurveDataImport.cpp`、`FbxSceneImportFactory.cpp`。全仓 grep `FbxSkinningImport` 零命中 | `Source/Editor/UnrealEd/Public/FbxImporter.h:598`（类声明）；`Source/Editor/UnrealEd/Private/Fbx/` 目录清单（**无** `FbxSkinningImport.cpp`、**无** `FbxMainImport` 之外的 Main） |
| `FSkeletalMeshImportData` 有 `BoneNames` 字段 | **没有**。骨骼名在 `RefBonesBinary[i].Name` 上，`FSkeletalMeshImportData` 自身无 `BoneNames` | `Source/Runtime/Engine/Public/Rendering/SkeletalMeshLODImporterData.h:330-354`（全部字段）；`:187-205`（`FBone.Name`） |
| 存在 `ESocketTransformSpace` / socket 的 `EditorOnly` 字段 | **两者都未找到**。socket 变换空间只有 `ERelativeTransformSpace`（4 档）；`USkeletalMeshSocket` 没有 `EditorOnly`，只有一个与之无关的 `bForceAlwaysAnimated` | `Source/Runtime/Engine/Classes/Components/SceneComponent.h:45-57`；`Source/Runtime/Engine/Classes/Engine/SkeletalMeshSocket.h:24-42` |

另：**dual quaternion skinning 未找到**（详见 §5.6）。

---

## ① 总览与模块入口索引

### 1.1 两条导入路径并存

UE 5.6 同时有**经典 FBX 路径**与**Interchange 路径**，二者最终都汇入同一个 `FSkeletalMeshImportData` / `FReferenceSkeleton` 数据模型：

```
[经典] UFbxFactory (Editor)
          └─ UnFbx::FFbxImporter  ── FBX SDK（Bind Pose / Cluster 是权重来源）
[Interchange] UInterchangeGLTFTranslator / 其它 translator
          └─ UInterchangeSkeletalMeshFactory ── Interchange SceneNode（抽象节点图）
                                    ↓  两者都产出
              SkeletalMeshImportData::FBone[]  +  FRawBoneInfluence[]
                                    ↓
              Skeleton / LODModel(Section + BoneMap) / RenderData / RefBasesInvMatrix
```

### 1.2 关键模块入口索引

| 职责 | 符号 | 位置 |
|---|---|---|
| 资产工厂（Editor 入口） | `UFbxFactory::FactoryCreateFile` | `Source/Editor/UnrealEd/Private/Fbx/FbxFactory.cpp:164` |
| 工厂内的骨骼网格分支 | 构造 `FImportSkeletalMeshArgs` → `ImportSkeletalMesh` | `Source/Editor/UnrealEd/Private/Fbx/FbxFactory.cpp:739-748` |
| 导入总控（唯一 importer 类） | `class FFbxImporter` | `Source/Editor/UnrealEd/Public/FbxImporter.h:598` |
| 打开/转换场景 | `FFbxImporter::OpenFile` / `ConvertScene` | `Source/Editor/UnrealEd/Private/Fbx/FbxMainImport.cpp:1081` / `:1499` |
| 场景内骨骼网格枚举 | `RecursiveFindFbxSkelMesh` / `FillFbxSkelMeshArrayInScene` | `FbxMainImport.cpp:2752` / `:2977` |
| 骨骼层级构建 | `ImportBones` | `Source/Editor/UnrealEd/Private/Fbx/FbxSkeletalMeshImport.cpp:952` |
| 骨骼网格主体（点/楔/面/权重） | `FillSkelMeshImporterFromFbx` | `FbxSkeletalMeshImport.cpp:3167` |
| 导入数据容器 | `class FSkeletalMeshImportData` | `Source/Runtime/Engine/Public/Rendering/SkeletalMeshLODImporterData.h:327` |
| 逐资产导入选项 | `class UFbxSkeletalMeshImportData` | `Source/Editor/UnrealEd/Classes/Factories/FbxSkeletalMeshImportData.h:44` |
| 骨骼名/层级落成 FReferenceSkeleton | `SkeletalMeshImportUtils::ProcessImportMeshSkeleton` | `Source/Editor/UnrealEd/Private/ImportUtils/SkeletalMeshImportUtils.cpp:165` |
| 权重排序/归一/截断 | `FLODUtilities::ProcessImportMeshInfluences` | `Source/Developer/SkeletalMeshUtilitiesCommon/Private/LODUtilities.cpp:62` |
| 网格构建（含 MikkTSpace） | `FMeshUtilities::BuildSkeletalMesh` / `FSkeletalMeshUtilityBuilder` | `Source/Developer/MeshUtilities/Private/MeshUtilities.cpp:3322`, `:3647`, `:4005` |
| Section 的 BoneMap 生成（骨块切分） | `SkeletalMeshTools::ChunkSkinnedVertices` | `Source/Developer/MeshUtilities/Private/SkeletalMeshTools.cpp:425`, `:579` |
| 逆绑定矩阵 | `USkeletalMesh::CalculateInvRefMatrices` | `Source/Runtime/Engine/Private/SkeletalMesh.cpp:2836` |
| Socket 类型 | `class USkeletalMeshSocket` | `Source/Runtime/Engine/Classes/Engine/SkeletalMeshSocket.h:13` |
| Socket 查找 | `USkeletalMesh::FindSocketAndIndex` / `FindSocketInfo` | `SkeletalMesh.cpp:5307` / `:5350` |
| Socket 变换求值 | `USkinnedMeshComponent::GetSocketTransform` | `Source/Runtime/Engine/Private/Components/SkinnedMeshComponent.cpp:3364` |
| 组件挂载 | `USceneComponent::AttachToComponent` | `Source/Runtime/Engine/Private/Components/SceneComponent.cpp:2439` |
| 一帧骨骼刷新调度 | `USkinnedMeshComponent::TickComponent` | `SkinnedMeshComponent.cpp:1732` |
| 骨骼刷新实现 | `USkeletalMeshComponent::RefreshBoneTransforms` | `Source/Runtime/Engine/Private/Components/SkeletalMeshComponent.cpp:3350` |
| 蒙皮矩阵（CPU 侧） | `UpdateRefToLocalMatrices` / `UpdateRefToLocalMatricesInner` | `Source/Runtime/Engine/Private/SkeletalRender.cpp:474` / `:357` |
| GPU 骨骼矩阵上传 | `FShaderDataType::UpdateBoneData` | `Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:353` |
| GPU 蒙皮 shader | `ComputeBoneMatrixWithLimitedInfluences` 等 | `Shaders/Private/GpuSkinCommon.ush:216-288` |
| 角色组件构成 | `ACharacter::ACharacter` | `Source/Runtime/Engine/Private/Character.cpp:70-137` |
| Interchange glTF 骨骼/skin | `UInterchangeGLTFTranslator::HandleGltfSkeletons` | `Plugins/Interchange/Runtime/Source/Import/Private/Gltf/InterchangeGltfTranslator.cpp:1385` |
| Interchange 骨骼层级 | `FSkeletonHelper::RecursiveAddBones` | `Plugins/Interchange/Runtime/Source/Import/Private/Mesh/InterchangeSkeletonHelper.cpp:242` |

---

## ② 导入管线数据流（ASCII）

### 2.1 经典 FBX 骨骼网格全链路

```
UFbxFactory::FactoryCreateFile                         FbxFactory.cpp:164
  └─ GetImportOptions(...)  -> FBXImportOptions         FbxImporter.h:117-215
  └─ FFbxImporter::ImportFromFile(Type="fbx")           FbxMainImport.cpp:1612
       └─ OpenFile -> Scene 就绪                        FbxMainImport.cpp:1081
       └─ ConvertScene()                                FbxMainImport.cpp:1499
            ├─ 轴系: RHS/Z-up/-Y-forward -> UE(+X forward)   :1526-1563
            ├─ JointPostConversionMatrix (bForceFrontXAxis 时 -90,-90,0) :1559-1566
            └─ 单位: FbxSystemUnit::cm.ConvertScene(Scene)  :1570-1576
  └─ FillFbxSkelMeshArrayInScene(...)                   FbxMainImport.cpp:2977
       └─ RecursiveFindFbxSkelMesh（有 eSkin deformer 的 mesh 才算骨骼网格）:2752-2759
  └─ FFbxImporter::ImportSkeletalMesh(Args)             FbxSkeletalMeshImport.cpp:1665
       ├─ FillSkeletalMeshImportData(...)               :1333
       │    ├─ FillSkeletalMeshImportPoints（Points）

       │    └─ FillSkelMeshImporterFromFbx(...)         :3167
       │         ├─ 逐面角建 Wedges（UV V 翻转 Y=1-uv1） :3834-3841, :3742
       │         ├─ Cluster -> Influences(Weight,Vert,Bone) :3861-3878
       │         ├─ 无 Skin 的 rigid mesh -> 全权重 1.0  :3881-3901
       │         └─ ImportBones(...)                     :952
       │              ├─ GetRootSkeleton（跳过 armature 空节点）FbxMainImport.cpp:2608
       │              ├─ BuildSkeletonSystem -> RecursiveBuildSkeleton :826 / :809
       │              ├─ RetrievePoseFromBindPose（校验/补全 bind pose）:860
       │              ├─ 重复骨名 -> Error 并 return false :1080-1099
       │              ├─ 多根 -> Error 并 return false   :1140-1147
       │              ├─ GlobalBind = PoseMatrix(优先) | Cluster::GetTransformLinkMatrix | EvaluateGlobalTransform :1154-1197
       │              ├─ Local = Inverse(Global[Parent]) * Global[Self]  :1215
       │              ├─ joint post-conversion 右乘      :1211
       │              ├─ NaN / 零缩放 检查               :1233-1266
       │              └─ 写 RefBonesBinary[LinkIndex]    :1228-1300
       ├─ ProcessImportMeshSkeleton(...)                 SkeletalMeshImportUtils.cpp:165
       │    ├─ FixupBoneName + FReferenceSkeletonModifier::Add :178-189
       │    └─ 重复骨名 -> Error return false             :182-187
       ├─ ProcessImportMeshInfluences(...)               SkeletalMeshImportUtils.cpp:223
       │    └─ FLODUtilities::ProcessImportMeshInfluences LODUtilities.cpp:62
       │         ├─ 排序 (Vert, -Weight, Bone)            :65-79
       │         ├─ 每顶点先归一 (1/TotalWeight)          :103-110
       │         ├─ 丢 weight < 1/65535 与超 12 个        :170-176
       │         ├─ 补零权重顶点 -> Bone0/Weight1         :150-161, :183-212
       │         └─ 左压稠密（供 CalcMaxBoneInfluences 用）SkeletalMeshLODModel.cpp:263-278
       └─ BuildSkeletalMesh（MeshDescription 路线）       FbxSkeletalMeshImport.cpp:2016-2025
            ├─ Skeletal_FindOverlappingCorners（位置焊接候选）MeshUtilities.cpp:3331
            ├─ Skeletal_ComputeTangents（MikkTSpace 分支） MeshUtilities.cpp:4005, :3647
            ├─ ChunkSkinnedVertices（骨块切分 + BoneMap） SkeletalMeshTools.cpp:425, :579
            └─ CalcMaxBoneInfluences / CalcUse16BitBoneIndex SkeletalMeshLODModel.cpp:245, :288
  └─ SkeletalMesh->CalculateInvRefMatrices()            SkeletalMesh.cpp:2836（PostLoad 路径 :4533）
```

### 2.2 `FSkeletalMeshImportData` 字段与语义（逐字段，全部实际读到）

`Source/Runtime/Engine/Public/Rendering/SkeletalMeshLODImporterData.h:327-354`

| 字段 | 类型 | 语义（含行号） |
|---|---|---|
| `Materials` | `TArray<FMaterial>` | 导入期材质名 + 解析后的 `TWeakObjectPtr<UMaterialInterface>`；`MaterialImportName` 是导入名（`:171-183`） |
| `Points` | `TArray<FVector3f>` | **DCC 原始顶点**（每控制点一条），不是渲染顶点（`:331`） |
| `Wedges` | `TArray<FVertex>` | 楔 = (Point 索引, UV×MAX_TEXCOORDS, Color, MatIndex)（`:332`，定义 `:225-281`）；相等性比较用 `UE_SMALL_NUMBER` 比 UV（`:250`） |
| `Faces` | `TArray<FTriangle>` | 三角面：3 个 `WedgeIndex` + `MatIndex` + `AuxMatIndex` + `SmoothingGroups` + 每角 `TangentX/Y/Z`（`:333`，定义 `:106-156`） |
| `RefBonesBinary` | `TArray<FBone>` | 绑定姿势骨骼：`Name` / `Flags` / `NumChildren` / `ParentIndex`（0 表示根）/ `BonePos`（`FJointPos`：`FTransform3f` + 调试用 Length/XSize/YSize/ZSize）（`:334`，定义 `:187-205`, `:88-103`） |
| `Influences` | `TArray<FRawBoneInfluence>` | 扁平 (Weight, VertexIndex, BoneIndex) 三元组，**未排序、未归一、未截断**（`:335`，定义 `:209-222`；`VertexIndex` 是 Points 索引） |
| `MeshInfos` | `TArray<FMeshInfo>` | 每个子 mesh 的 `NumVertices/StartImportedVertex`（`:336`, `:48-53`） |
| `PointToRawMap` | `TArray<int32>` | 当前点索引 → 原始导入点索引（焊接/拆点后仍可回溯）（`:337`；不平滑拆分时填 `i=i`，`FbxSkeletalMeshImport.cpp:1471-1474`） |
| `NumTexCoords` / `MaxMaterialIndex` / `bHasVertexColors` / `bHasNormals` / `bHasTangents` | 标量 | 导入期统计（`:338-342`） |
| `MorphTargets` + `MorphTargetModifiedPoints` + `MorphTargetNames` | `TArray<FSkeletalMeshImportData>` 等 | **递归嵌套的完整导入数据**（morph 是一份独立的 Points/Influences），配 TSet 记录被改动点（`:344-347`） |
| `AlternateInfluences` + `AlternateInfluenceProfileNames` | 同上 | 交替蒙皮权重 profile（`:349-351`） |
| `VertexAttributes` + `VertexAttributeNames` | `FVertexAttribute`（float 数组 + 分量数） | 单通道 weight map 之类（`:353-354`, `:296-315`） |

**要点**：`Influences` 的 `BoneIndex` 直接就是 `RefBonesBinary` 的下标，而 `RefBonesBinary` 的顺序 == 后续 `FReferenceSkeleton` 的顺序（`ProcessImportMeshSkeleton` 按同一顺序 `Add`，`SkeletalMeshImportUtils.cpp:175-190`）。这是 UE「导入层级 / 绑定姿势 / 权重索引」三者对齐的唯一契约。

### 2.3 骨骼层级构建的三个关键决策

1. **什么样节点算骨骼**：`IsUnrealBone` 接受 `eSkeleton` / `eMesh` / `eNull`，但把匹配 `UAnimationSettings::TransformAttributeNames` 的 null 节点排除（这些是"纯变换属性"而非骨骼）——`FbxSkeletalMeshImport.cpp:769-807`。这解释了 UE 为什么允许"mesh 作为骨骼祖先"（`GetRootSkeleton` 里对带 skin 的 mesh 祖先 `break`，`:2636-2642`）。
2. **根骨选取**：不是"场景第一个骨骼"，而是"所有 cluster 的 link 往上爬到最顶的 UnrealBone"再取集合，去重后逐个递归 —— `GetRootSkeleton`（`FbxMainImport.cpp:2608-2654`）+ `BuildSkeletonSystem`（`FbxSkeletalMeshImport.cpp:826-858`）。特殊防御：Blender 导出的 `armature` 空节点会被跳过（`:2616-2625`）。
3. **bind pose / inverse bind 的来源**（这是最容易抄错的地方）：
   - **骨骼本地变换**：`Local = Inverse(Global[Parent]) * Global[Self]`，根骨直接用 Global（`FbxSkeletalMeshImport.cpp:1212-1226`）。
   - **Global 的优先级**（同一段，`:1150-1198`）：① FBX `Pose`（`RetrievePoseFromBindPose` 校验通过的 bind pose）→ ② `FbxCluster::GetTransformLinkMatrix()`（bind pose 缺失时的标准补偿）→ ③ `FbxNode::EvaluateGlobalTransform()`（最后兜底）。
   - **UE 侧根本没有从文件读 inverse bind matrix**：`USkeletalMesh::RefBasesInvMatrix[b] = Inverse(ComposedRefPose[b])`，而 `ComposedRefPose[b] = RefPose[b] * ComposedRefPose[parent]`（`SkeletalMesh.cpp:2852-2877`）。**inverse bind 是"从 ref pose 反算"出来的，不是导入的**。这一点直接决定 Maho 的 `FSkeletonDesc::InverseBindMatrices` 应该是**可选缓存**而非必需输入（见 §7）。
   - `bUseT0AsRefPose` 时用 time-0 全局变换覆盖 bind pose（`:1199-1208`），并置 `bOutDiffPose` 供上层提示。

### 2.4 单位：UE 是厘米，但**没有 `0.01` 常量**

| 路径 | 机制 | 位置 |
|---|---|---|
| FBX | `Scene->GetGlobalSettings().GetSystemUnit() != FbxSystemUnit::cm` 时执行 `FbxSystemUnit::cm.ConvertScene(Scene)`，**由 FBX SDK 做单位换算**，引擎侧无缩放系数 | `FbxMainImport.cpp:1570-1576`（注释明写"base unit in both FBX and Unreal is centimeters"） |
| FBX 额外用户缩放 | `FBXImportOptions::ImportUniformScale`（float） | `FbxImporter.h:136` |
| `ImportUniformScale` 默认值 | `1.0f` | `Source/Editor/UnrealEd/Private/Fbx/FbxAssetImportData.cpp:20` |
| `ImportUniformScale` 落地 | `BuildFbxMatrixForImportTransform` 组 `FbxAMatrix(T, R, S)`，随后乘进**根骨骼**变换 | `FbxMainImport.cpp:2729-2742`；根骨应用点 `FbxSkeletalMeshImport.cpp:1314-1323` |
| glTF | `GltfUnitConversionMultiplier = 100.f`（米→厘米），作用于 mesh 顶点与所有 node 平移 | `Plugins/Interchange/Runtime/Source/Import/Private/Gltf/InterchangeGltfPrivate.h:24`；`SetUniformScale` 调用 `InterchangeGltfMesh.cpp:112`、`:286`；`ScaleNodeTranslations` `InterchangeGltfTranslator.cpp:607` |

**结论**：FBX 的单位靠 SDK 归一 + `ImportUniformScale`（默认 1）二次修正；glTF 靠硬编码 100。**不存在 0.01 常量**（`ConvertDist` 只是 `(float)Distance` 直通 + 有限性校验，`FbxUtilsImport.cpp:156-162`）。

### 2.5 LOD / Section / BoneMap 布局

| 结构 | 位置 | 关键字段 |
|---|---|---|
| `FSkelMeshSection`（编辑期 LOD） | `Source/Runtime/Engine/Public/Rendering/SkeletalMeshLODModel.h:24-195` | `SoftVertices`（`:61`）、`BoneMap`（`:75`）、`NumVertices`、`MaxBoneInfluences` 默认 **4**（`:81`, `:135`）、`bUse16BitBoneIndex`（`:84`）、`BaseVertexIndex`/`BaseIndex` |
| `FSkelMeshRenderSection`（运行期） | `Source/Runtime/Engine/Public/Rendering/SkeletalMeshLODRenderData.h:30-125` | 同构的 `BoneMap`（`:68`）、`MaxBoneInfluences` 默认 **4**（`:74`, `:98`） |
| `FSkeletalMeshLODRenderData` | 同文件 `:127-159` | `RenderSections`、`SkinWeightVertexBuffer`（`:141`）、`ActiveBoneIndices`（`:157`）、`RequiredBones`（`:159`） |
| 每个 Section 独立 BoneMap 的**理由** | `SkeletalMeshTools.cpp:526-580` | 按三角形"所需唯一骨骼集合"装箱，`NumUniqueBones + BoneMap.Num() <= MaxBonesPerChunk`（`:552`），装不下就新开一个 chunk；新 chunk 用 `AddUnique` 建自己的 `BoneMap`（`:579`），并把顶点的 `InfluenceBones[i]` **就地改写成 chunk 局部索引**（`:591-598`） |
| 局部→全局重映射（构建期） | `Source/Developer/MeshBuilder/Private/SkeletalMeshBuilder.cpp:551-555` | `BoneIndices[Influence] = Section.BoneMap[SoftVertex.InfluenceBones[Influence]]` |
| 局部→全局重映射（GPU 上传期） | `GPUSkinVertexFactory.cpp:378-419` | `RefToLocalIdx = BoneMap[BoneIdx]`（`:395`），`FMatrix3x4` 写入（`:399-417`） |
| 局部→全局重映射（LOD 重建期） | `SkeletalMeshImportUtils.cpp:582-603` | 从源 LOD 的 `BoneMap` 还原全局索引，再在新 Section 的 `BoneMap` 里 `Find`/`Add` |
| 16-bit 判定 | `SkeletalMeshLODModel.cpp:288-305` | 只要 section 内出现局部骨骼索引 > 255 就置 `bUse16BitBoneIndex = true` |

**为什么值得每 Section 一份**（可移植结论）：GPU 每个 section 只上传自己的骨骼调色板（`UpdateBoneData` 的 `NumBones = BoneMap.Num()`，`GPUSkinVertexFactory.cpp:360`），于是 ① 单 section 的骨骼数受 `MaxGPUSkinBones` 预算约束而非全骨架规模；② 顶点骨骼索引可压到 8 bit（`bUse16BitBoneIndex` 默认 false），顶点带宽减半；③ 骨块切分让"远 LOD 的 200 根骨角色"只保留本块用到的十几根骨。

---

## ③ Socket 变换链与挂载语义

### 3.1 `USkeletalMeshSocket` 全部字段

`Source/Runtime/Engine/Classes/Engine/SkeletalMeshSocket.h:13-126`

| 字段 | 类型/默认 | 语义 | 行号 |
|---|---|---|---|
| `SocketName` | `FName` | socket 唯一名（在 **mesh + skeleton 合并域**内唯一，见 3.3） | `:24-25` |
| `BoneName` | `FName` | 挂在哪根骨上；按名字而不是索引存（骨架可重定向） | `:27-28` |
| `RelativeLocation` | `FVector = ZeroVector` | 相对**骨骼局部坐标系**的位移（cm） | `:30-31` |
| `RelativeRotation` | `FRotator = ZeroRotator` | 相对骨骼局部坐标系的旋转（度） | `:33-34` |
| `RelativeScale` | `FVector = OneVector` | 相对缩放 | `:36-37` |
| `bForceAlwaysAnimated` | `bool = true` | **若为 true，则此 socket 所依赖的骨骼链即使被 LOD 裁骨也强制参与求值**（注释原文："will always be evaluated, even if it had previously been removed due to the current lod setting"） | `:39-42` |
| （`EditorOnly`） | —— | **未找到**。本类无此字段 | —— |
| 成员函数 | | `GetSocketLocation` / `InitializeSocketFromLocation` / `GetSocketMatrix` / `GetSocketLocalTransform` / `GetSocketTransform` / `GetSocketMatrixWithOffset` / `GetSocketPositionWithOffset` / `AttachActor` | `:50-105` |

`GetSocketLocalTransform()` 就是 `FTransform(RelativeRotation, RelativeLocation, RelativeScale)`，**不做任何修正**（`SkeletalMesh.cpp:7114-7117`）。

### 3.2 双归属：`USkeleton::Sockets` 与 `USkeletalMesh::Sockets`

| 事实 | 证据 |
|---|---|
| 两个独立数组，类型相同 | `Source/Runtime/Engine/Classes/Animation/Skeleton.h:379`；`Source/Runtime/Engine/Classes/Engine/SkeletalMesh.h:2394-2395`（`Sockets` 是 `private`） |
| 默认**优先 mesh**：编辑器路径先线性扫 `Sockets`，找不到才问 skeleton | `SkeletalMesh.cpp:5315-5335`（`FindSocketAndIndex`），`:5361-5385`（`FindSocketInfo`） |
| Cooked 路径：`SocketMap` 先插 mesh socket，skeleton socket 只在"名字不冲突"时补进 | `SkeletalMesh.cpp:5450-5480`（`RebuildSocketMap`，`#if !WITH_EDITOR` 才编进去；`:5472` 的 `if (!SocketMap.Contains(...))` 就是优先级） |
| 索引域是**拼接**的：`[0, mesh.Num())` 是 mesh，之后是 skeleton；`GetSocketByIndex` 与 `NumSockets` 都按此拼接 | `SkeletalMesh.cpp:5402-5421` |
| `AddSocket(InSocket, bAddToSkeleton=true)` 会把 socket **复制**一份到 skeleton（两个 UObject，同名不同 Outer） | `SkeletalMesh.cpp:5278-5292`（`DuplicateObject<USkeletalMeshSocket>(InSocket, CurrentSkeleton)` :5288） |
| 加 socket 的校验：Outer 必须是本 mesh、名字在合并域内唯一、BoneName 必须存在（None 则落到 0 号骨） | `SkeletalMesh.cpp:5219-5266` |

**可移植结论**：把 socket 放在"骨架（共享）"还是"网格（特化）"上，本质是**资产复用 vs 单模型特化**。UE 的解析顺序是 mesh 覆盖 skeleton，且 skeleton 的同名 socket 会被 mesh 顶掉。Maho 若只想一套，建议只做 skeleton 级 + mesh 级 override 表（一个 `TMap<FName, FSkeletalSocketDesc>`），别复制 UObject。

### 3.3 `GetSocketTransform` 的精确计算链

`Source/Runtime/Engine/Private/Components/SkinnedMeshComponent.cpp:3364-3428`

```cpp
FTransform OutSocketTransform = GetComponentTransform();          // :3368  ← 兜底值就是组件变换
if (InSocketName != NAME_None) {
    FTransform SocketLocal; int32 SocketBoneIndex;
    Socket = GetSocketInfoByName(InSocketName, SocketLocal, SocketBoneIndex);  // :3374
    if (Socket) {
        if (TransformSpace == RTS_ParentBoneSpace) return SocketLocal;          // :3378-3382
        if (SocketBoneIndex != INDEX_NONE) {
            FTransform BoneTransform = GetBoneTransform(SocketBoneIndex);       // :3386  ← 已含 ComponentToWorld
            OutSocketTransform = SocketLocal * BoneTransform;                   // :3387
        }
    } else {
        // 名字当骨骼名再试一次（socket 缺失时的骨骼回退）
        int32 BoneIndex = GetBoneIndex(InSocketName);                           // :3392
        if (BoneIndex != INDEX_NONE) {
            OutSocketTransform = GetBoneTransform(BoneIndex);                   // :3395
            if (TransformSpace == RTS_ParentBoneSpace) { /* 相对父骨 */ }        // :3397-3406
        }
    }
}
switch (TransformSpace) {
  case RTS_Actor:     return OutSocketTransform.GetRelativeTransform(Actor->GetTransform()); // :3413-3419
  case RTS_Component: return OutSocketTransform.GetRelativeTransform(GetComponentTransform()); // :3421-3424
}
return OutSocketTransform;   // 默认 RTS_World                     // :3427
```

把 `GetBoneTransform` 展开（`SkinnedMeshComponent.cpp:2242-2322`）：

```
GetBoneTransform(bone)  =  GetComponentSpaceTransforms()[bone] * GetComponentTransform()
                       =  CST_bone * ComponentToWorld
SocketWorld             =  SocketLocal * CST_bone * ComponentToWorld
```

其中 `SocketLocal` 是 `Socket->GetSocketLocalTransform()`（`SkeletalMesh.cpp:7114-7117`，由 `FindSocketInfo` 返回，`SkeletalMesh.cpp:5368`），`CST_bone` 是 `AnimInstance` 求值后由 `RefreshBoneTransforms` 写入的 component-space 数组（见 §4）。`GetBoneMatrix` 是同一公式的矩阵版（`:2232`），且**额外**处理 `LeaderPoseComponent`（`:2202-2226`）。

**`ERelativeTransformSpace` 四档语义**（`Source/Runtime/Engine/Classes/Components/SceneComponent.h:45-57`）：

| 枚举 | 含义 | 在 `GetSocketTransform` 中的处理 |
|---|---|---|
| `RTS_World`（0，默认） | 世界空间 | 直接返回 `OutSocketTransform` |
| `RTS_Actor` | 相对拥有者 Actor | `GetRelativeTransform(Actor->GetTransform())`（无 Owner 时落到世界） |
| `RTS_Component` | 相对本组件 | `GetRelativeTransform(GetComponentTransform())` |
| `RTS_ParentBoneSpace` | 相对**父骨骼** | socket 命中：直接返回 `SocketLocal`（`:3381`——注意这是 `SocketLocal`，即已经是"相对骨骼"）；骨骼回退命中：`OutSocketTransform.GetRelativeTransform(GetBoneTransform(ParentIndex))`，父骨无效时退到相对组件（`:3397-3406`） |

**socket 不存在时的回退**：函数**绝不返回失败**（返回类型就是 `FTransform`）。语义是三级降级：socket → 同名骨骼 → `GetComponentTransform()`（`:3368` 初始化 + `:3390-3408` 的 if/else 结构）。`DoesSocketExist(name)` 是独立的布尔查询（`:3548-3551`），`GetSocketBoneName` 返回 `NAME_None` 表示不存在（`:3553-3567`，且它**先查 socket 再查骨骼**，`FindSocket` 命中即返回该 socket 的 `BoneName`，`:3564-3566`）。

**每组件级 socket 重定向（值得抄的一个小机制）**：`SocketOverrideLookup` 允许同一个组件把 `SourceSocketName` 映射到 `OverrideSocketName`（`SkinnedMeshComponent.cpp:3432-3433`、`:3461-3462`、`:3560-3561`），入口 `AddSocketOverride`（`:3487`）。用途：同一套动画/骨骼挂不同的武器 socket 时，改组件上的映射表而不是改资产。Maho 若做"武器槽位可在运行时换手"，这是最省事的做法。

> **Maho 必须显式区分这两个语义**：`TryGetSocketTransform(name, space, out)` 返回 bool，且"名字既不是 socket 也不是骨骼"必须报错而不是静默给组件变换——UE 的静默降级是长期痛点（挂点写错时武器贴在角色原点，无任何日志）。

### 3.4 `FindSocket` / `FindSocketInfo` 查找顺序

见 3.2 表。补充两点：

- `FindSocketInfo` 额外产出 `OutTransform`（socket local）、`OutBoneIndex`、`OutIndex`；`OutBoneIndex` 用 **mesh 的 RefSkeleton** 解析 socket 的 `BoneName`（`SkeletalMesh.cpp:5369`, `:5382`），所以"骨架共享 socket 但本 mesh 无此骨"会得到 `OutBoneIndex == INDEX_NONE`，此时 `GetSocketTransform` 只返回 `SocketLocal * ComponentTransform` 之外**什么都不加**——即退化成"组件空间下的 socket 局部变换"（`SkinnedMeshComponent.cpp:3384` 的 `if (SocketBoneIndex != INDEX_NONE)` 不成立，`OutSocketTransform` 保持 `:3368` 的组件变换）。这是一个真实存在的静默错误面。
- `USkeletalMeshSocket` 与 `UStaticMeshSocket` 的差异：

| 维度 | `USkeletalMeshSocket` | `UStaticMeshSocket` |
|---|---|---|
| 父级 | `BoneName`（骨骼） | **无父级**，直接相对 mesh |
| 变换字段 | `RelativeLocation/Rotation/Scale` | 同三件套 |
| 额外数据 | `bForceAlwaysAnimated` | `Tag`（`FString`）、`PreviewStaticMesh`、`bSocketCreatedAtImport` |
| 导入期保护 | 无 | 注释明写"importer 只删改导入期创建的 socket，不动编辑器创建的"（`StaticMeshSocket.h:44-46`） |
| 变换求值 | `GetSocketMatrix` = `RelSocketMatrix * BoneMatrix`（`SkeletalMesh.cpp:7100-7112`） | `GetSocketTransform` 走 StaticMeshComponent 的组件变换 |
| 文件 | `SkeletalMeshSocket.h:13` | `StaticMeshSocket.h:15` |

### 3.5 挂载语义：`AttachToComponent` + `FAttachmentTransformRules`

`Source/Runtime/Engine/Classes/Engine/EngineTypes.h:58-106`

| 规则 | 语义（注释原文要点） | 实现（`SceneComponent.cpp:2668-2726`） |
|---|---|---|
| `KeepRelative` | 保留当前 relative 值不变 | location/rotation/scale 三个 switch 都 `break`，什么都不写 |
| `KeepWorld` | 反算 relative 使世界变换不变 | `SetRelativeXxx_Direct(RelativeTM.GetXxx())`，`RelativeTM = ComponentTransform.GetRelativeTransform(SocketTransform)`（`:2650`）；若该轴是 absolute 则直接抄世界值（`:2674-2681`） |
| `SnapToTarget` | 贴到挂点上 | location=0、rotation=0、scale=1（`:2683-2685`, `:2703-2705`, `:2723-2725`） |

预设组合见 `EngineTypes.h:76-79`：`KeepRelativeTransform` / `KeepWorldTransform` / `SnapToTargetNotIncludingScale` / `SnapToTargetIncludingScale`（后者 scale 也是 `SnapToTarget`）。

**挂到 socket 上的标准做法**（UE 自己的实现就是唯一权威）：

```cpp
// 1) 一次性挂到 socket（SnapToTarget 让 relative 归零，socket 变换即目标）
Weapon->AttachToComponent(MeshComp, FAttachmentTransformRules::SnapToTargetNotIncludingScale, TEXT("HandR_Socket"));

// 2) 需要偏移时，用【socket 的 relative 值】而不是重新 Attach
Weapon->SetRelativeTransform(OffsetInSocketSpace);
```

理由在 `USceneComponent::CalcNewComponentToWorld`（`SceneComponent.h:1232-1250`）里写死了：

```cpp
return NewRelativeTransform * Parent->GetSocketTransform(SocketName);   // :1241
```

也就是说 **`ComponentToWorld` 每次更新都会重新求 `Parent->GetSocketTransform(AttachSocketName)`**；`UpdateComponentToWorldWithParent` 走同一条路（`SceneComponent.cpp:3460`）。因此**挂一次就够，之后每帧自动跟随骨骼**；`UpdateChildTransforms` 甚至为此提供 `EUpdateTransformFlags::OnlyUpdateIfUsingSocket` 优化（只更新用了 socket 的子组件，`SceneComponent.cpp:3041-3061`）。

**为什么不能每帧 Attach**（三条硬理由，全部有代码依据）：
1. Attach 会做 `Parent->AttachChildren` 链表维护、`AddToCluster`、`ModifiedAttachChildren`、`UpdateOverlaps`、可能 `WeldToImplementation`（`SceneComponent.cpp:2630-2757`）——每帧做是纯浪费，而且 welded body 会反复重建物理约束。
2. Attach 内部**再求一次** `GetSocketTransform`（`:2642`）并做 NaN 诊断（`:2643-2657`）；在骨骼刷新之前调用会写到**上一帧的姿势**上（见 §4）。
3. `SnapToTarget` 会把 relative 清零（`:2684`）——每帧 attach 等于每帧丢弃你设置的偏移。

### 3.6 负缩放 / 镜像与坐标系约定

- **坐标系**：UE 世界是**左手、Z-up、+X 前方**（`FbxMainImport.cpp:1528-1532` 注释："we use -Y as forward axis here when we import … our forward axis is technically +X"）。FBX 导入时把 `-Y` 当 forward 是为了模仿 Maya/Max 的"+X 朝向导出后在引擎里仍朝 +X"。
- **负缩放会翻转旋转**：`SceneComponent.cpp:3401-3417` 注释明写 "in order to support mirroring, you'll have to use `FTransform.GetRelativeTransform` because **negative scale should flip the rotation**"，代码分支用 `FTransform::AnyHasNegativeScale(GetRelativeScale3D(), ParentToWorld.GetScale3D())` 判断后改用完整矩阵路径重算，而不是分量相除。
- **socket 的相对旋转与骨骼坐标系**：socket 的 `RelativeRotation` 是相对**骨骼局部坐标系**的旋转（骨骼自身朝向，UE 骨骼约定 X 沿骨长）。`GetSocketMatrix` 用 `FScaleRotationTranslationMatrix(RelativeScale, RelativeRotation, RelativeLocation) * BoneMatrix`（`SkeletalMesh.cpp:7106-7107`），**先 socket 后骨骼**，顺序不能反。
- 轴向修正的额外一层：`bForceFrontXAxis` 时 `JointOrientationMatrix.SetR(-90,-90,0)` 会被右乘进每根骨的 Global（`FbxMainImport.cpp:1559-1566` + `FbxSkeletalMeshImport.cpp:1211`）。

---

## ④ 组件装配与一帧求值顺序

### 4.1 `USkinnedMeshComponent` / `USkeletalMeshComponent` 职责切分

| 职责 | 归属 | 位置 |
|---|---|---|
| 骨骼变换缓存 `ComponentSpaceTransforms` 的**读写接口** | `USkinnedMeshComponent` | `SkinnedMeshComponent.h:1628-1650`（`GetComponentSpaceTransforms` / `GetNumComponentSpaceTransforms`） |
| 骨骼矩阵/变换查询 `GetBoneMatrix` / `GetBoneTransform` | `USkinnedMeshComponent`（含 LeaderPose 分支） | `SkinnedMeshComponent.cpp:2192-2322` |
| Socket 求值 | `USkinnedMeshComponent`（`GetSocketTransform` 是虚函数，`SceneComponent.h:853`） | `SkinnedMeshComponent.cpp:3364` |
| **骨骼刷新调度**（何时 tick / 何时刷新） | `USkinnedMeshComponent::TickComponent` | `SkinnedMeshComponent.cpp:1732-1813` |
| **骨骼刷新实现**（求值 + 回写 CST） | `USkeletalMeshComponent::RefreshBoneTransforms` | `SkeletalMeshComponent.cpp:3350-...` |
| 后处理（缓存、插值、bounds、渲染脏标） | `USkeletalMeshComponent::PostAnimEvaluation` / `FinalizeBoneTransforms` | `SkeletalMeshComponent.cpp:3682`, `:5769` |
| Bounds | `USkinnedMeshComponent::CalcBounds` / `CalcMeshBound` / `UpdateBounds` | `SkinnedMeshComponent.cpp:2039` / `:2090` / `:2048` |
| 可见性 / LOD 驱动的 tick 降级 | `EVisibilityBasedAnimTickOption` | `SkinnedMeshComponent.h:91-113`；判定 `:1679-1697` |
| 骨骼姿势来源复用（多 mesh 共享骨架） | `LeaderPoseComponent`（旧名 `MasterPoseComponent`，5.1 起废弃） | `SkinnedMeshComponent.h:289` / `:292-293`；`SetLeaderPoseComponent` `:1776`；映射表 `LeaderBoneMap` `:468` |
| 从 leader 借用 bounds | `bUseBoundsFromLeaderPoseComponent`（旧名 `bUseBoundsFromMasterPoseComponent`） | `SkinnedMeshComponent.h:766-775`；用点 `SkinnedMeshComponent.cpp:2128-2131` |
| 用父组件 bounds | `bUseAttachParentBound`（`USceneComponent` 层） | `SceneComponent.h:256`；用点 `SceneComponent.cpp:1822-1827`（注释："parents tick first before child, so this should work correctly"） |

**`EVisibilityBasedAnimTickOption` 五档**（`SkinnedMeshComponent.h:93-113`）：

| 值 | TickPose | RefreshBoneTransforms |
|---|---|---|
| `AlwaysTickPoseAndRefreshBones` | 总是 | 总是 |
| `AlwaysTickPose` | 总是 | 仅渲染时 |
| `OnlyTickMontagesAndRefreshBonesWhenPlayingMontages` | 渲染时全量，未渲染只跑 montage | 同上 |
| `OnlyTickMontagesWhenNotRendered` | 同上 | 未渲染不刷 |
| `OnlyTickPoseWhenRendered` | 仅渲染时 | 仅渲染时 |

两个开关的默认值不同层：`USkinnedMeshComponent` 构造里是 `AlwaysTickPoseAndRefreshBones`（`SkinnedMeshComponent.cpp:452`），`USkeletalMeshComponent` 构造里覆盖为 `OnlyTickMontagesWhenNotRendered`（`SkeletalMeshComponent.cpp:524-525`）；`ACharacter` 又把 Mesh 显式设成 `AlwaysTickPose`（`Character.cpp:124`）。

### 4.2 一帧内求值顺序（**这是本项目最该照抄的一段**）

`USkinnedMeshComponent::TickComponent`（`SkinnedMeshComponent.cpp:1732-1813`）逐行：

```
1. Super::TickComponent(...)                    :1747   // ActorComponent 的蓝图事件 / latent
2. bRecentlyRendered = LastRenderTime > Now-1s  :1754   // 必须先算，后面全依赖它
3. UpdateLODStatus() -> bLODHasChanged           :1766   // 注释 :1757-1758 明写
                                                        // "must be done BEFORE animation Update and Evaluate"
4. if (ShouldTickPose()) TickPose(DeltaTime,false) :1774-1777
        └─ USkeletalMeshComponent::TickPose     : 2064
             └─ 若 ShouldTickAnimation(): TickAnimation  :2087
                  └─ TickAnimInstances            : 1909
                       └─ AnimScriptInstance->UpdateAnimation(dt*GlobalAnimRateScale, bNeedsValidRootMotion) :1933
5. if (ShouldUpdateTransform(bLODHasChanged))    :1780
     ├─ 有 LeaderPoseComponent -> UpdateFollowerComponent()  :1789
     └─ 否则 -> RefreshBoneTransforms(ThisTickFunction)      :1793
             └─ RecalcRequiredBones(预测 LOD) / RecalcRequiredCurves  :3384-3394
             └─ （可选）并行求值 DispatchParallelEvaluationTasks     :3488
             └─ 否则 GT 上 DoParallelEvaluationTasks_OnGameThread    :3496
                  └─ PostAnimEvaluation                              :3682
                       └─ （URO 路径）缓存/插值                       :3731-3759
6. else if (VisibilityBasedAnimTickOption == AlwaysTickPose) DispatchParallelTickPose :1796-1799
```

**骨骼缓冲如何"生效"，以及 socket 为什么必须等它**（这一段全部逐行读过，是本报告最硬的依据）：

- `RefreshBoneTransforms` 的求值结果先落到 **editable** 缓冲，最后由 `PostAnimEvaluation` 收尾（`SkeletalMeshComponent.cpp:3536` 调用点 / `:3682` 实现）。
- 真正"翻转成可读"的是 `USkinnedMeshComponent::FinalizeBoneTransform()`：`FlipEditableSpaceBases()` + `bHasValidBoneTransform = true`（`SkinnedMeshComponent.cpp:4732-4747`）；`FlipEditableSpaceBases` 在 `bDoubleBufferedComponentSpaceTransforms` 时交换 `CurrentReadComponentTransforms` / `CurrentEditableComponentTransforms` 两个索引（`:4749-4773`）。**这就是"可读姿势"与"正在写的姿势"之间的那道闸**。
- `USkeletalMeshComponent::FinalizeBoneTransform()` 在 `Super::FinalizeBoneTransform()` **之后**才分发 anim notify，注释原文："After pose has been finalized, dispatch AnimNotifyEvents in case they want to use **up to date pose**. (For example **attaching** particle systems to **up to date sockets**)"（`SkeletalMeshComponent.cpp:5765-5784`，注释在 `:5773-5774`）。**UE 自己就是用"notify 在骨骼 finalize 之后"来保证挂 socket 的粒子/武器拿到新姿势的。**
- 渲染侧：`FSkeletalMeshObjectGPUSkin::Update` 才算 `ReferenceToLocal` 蒙皮矩阵（`SkeletalRenderGPUSkin.cpp:2709-2710` → `UpdateRefToLocalMatrices`，`SkeletalRender.cpp:474`），再按 section 的 `BoneMap` 上传（`SkeletalRenderGPUSkin.cpp:862-867` → `GPUSkinVertexFactory.cpp:353-424`）。
- bounds/渲染脏标的更新点：`UpdateBounds(); MarkRenderDynamicDataDirty();` 出现在 `SkeletalMeshComponent.cpp:1336-1338`（InitAnim 收尾）；URO/正常 tick 路径各自还有更新点，本报告未逐条穷举 —— 记为**未完全展开**。
- **所以**：`GetSocketTransform` 读的 `ComponentSpaceTransforms` 只在上面的 flip 之后才是本帧值。**在 `TickComponent` 之前（TickGroup 更早的阶段、或别的组件的 `Tick` 里）取 socket，拿到的是上一帧姿势。** 这也是 `ACharacter` 要给 Mesh 的 tick 加前置依赖的原因：

```cpp
Mesh->PrimaryComponentTick.AddPrerequisite(CharacterMovement, CharacterMovement->PrimaryComponentTick);  // Character.cpp:154
```

以及 `USceneComponent::UpdateComponentToWorld` 会在**自己的**更新里重新求父 socket（`SceneComponent.h:1241`）——所以子组件（武器）的世界变换必须发生在父（角色 Mesh）骨骼刷新之后，否则武器的父 socket 变换是旧的。UE 靠 tick 顺序 + `AttachChildren` 传播顺序（`SceneComponent.cpp:3039-3073`）保证这一点，**没有**"骨骼变了自动重发子组件"的机制。

### 4.3 `UAnimInstance` 与 `USkeletalMeshComponent` 的最小契约

| 契约点 | 归属 | 位置 |
|---|---|---|
| 组件持有 `AnimClass`（TSubclassOf）与实例 `AnimScriptInstance` | 组件 | `SkeletalMeshComponent.h:378-383` |
| `bEnableAnimation` 是总开关，`RefreshBoneTransforms` 第一句就 `if(!bEnableAnimation) return;` | 组件 | `SkeletalMeshComponent.h:802`；`SkeletalMeshComponent.cpp:3356-3359` |
| 更新入口 `UpdateAnimation(DeltaSeconds, bNeedsValidRootMotion, UpdateFlag)` | AnimInstance | `AnimInstance.h:1347` |
| 更新阶段顺序：`PreUpdateAnimation` → `UpdateMontage` / `UpdateMontageSyncGroup` / `UpdateMontageEvaluationData` → `NativeUpdateAnimation` → `BlueprintUpdateAnimation` → 子系统 PostUpdate | AnimInstance | `AnimInstance.cpp:615-659`（montage **先于** native/BP，注释 `:617-618`） |
| `NativeUpdateAnimation(float)` 是 C++ override 点；`NativeThreadSafeUpdateAnimation` 才是 worker 线程该干活的地方 | AnimInstance | `AnimInstance.h:1372-1378` |
| Montage 播放在 AnimInstance 上（`Montage_Play` 等），**不在组件上** | AnimInstance | `AnimInstance.h:613-621` |
| 求值后再回调组件：`PreEvaluateAnimation` / `ParallelEvaluateAnimation` / `PostEvaluateAnimation` | AnimInstance → 组件 | `AnimInstance.h:1356-1367`；组件侧调用点 `SkeletalMeshComponent.cpp:3459`（`DoInstancePreEvaluation`） |
| 组件把 dt 缩放与 URO 补偿算好后**才**交给 AnimInstance | 组件 | `SkeletalMeshComponent.cpp:2073-2087`（`DeltaTimeForTick`）、`:1933`（`DeltaTime * GlobalAnimRateScale`） |

**最小契约（可移植）**：组件负责「什么时候 tick / dt 是多少 / 要不要跳帧 / 求值后如何回写」；AnimInstance 负责「把我的 local pose 算出来 / 播 montage / 产 notify」。两者之间只交换 **local pose 数组 + dt + root-motion 标记 + notify 队列**，不交换别的。

### 4.4 `ACharacter` 的组件构成与变换层级

`Source/Runtime/Engine/Private/Character.cpp:70-137`、`139-171`；`Source/Runtime/Engine/Classes/GameFramework/Character.h:266-274`

| 组件 | 变量 | 挂接 | 备注 |
|---|---|---|---|
| `UCapsuleComponent` | `CapsuleComponent`（`Character.h:274`） | **RootComponent**（`Character.cpp:84`） | `InitCapsuleSize(34, 88)`（`:77`；UE 厘米 ⇒ 半径 34cm、半高 88cm ⇒ 身高 176cm） |
| `UCharacterMovementComponent` | `CharacterMovement`（`Character.h:270`） | **不是** SceneComponent，`UpdatedComponent = CapsuleComponent`（`:113`） | 移动算在胶囊上，不驱动 Mesh |
| `USkeletalMeshComponent` | `Mesh`（`Character.h:266`） | `Mesh->SetupAttachment(CapsuleComponent)`（`:128`） | 相对偏移由蓝图/构造设；`AlwaysTickPose`（`:124`）；`TickGroup = TG_PrePhysics`（`:127`）；与 CharacterMovement 的 tick 前置依赖（`:154`） |
| `UArrowComponent`（仅编辑器） | `ArrowComponent` | 挂胶囊 | `CreateEditorOnlyDefaultSubobject`（`:97-107`） |

**"角色"在组件层的最小职责集合**（只看所有权与层级，不碰移动算法）：
1. 一个**根碰撞体**（胶囊）承载世界变换与移动；
2. 一个**移动组件**，以胶囊为 `UpdatedComponent`，在胶囊变换上做积分；
3. 一个**骨骼网格组件**，作为胶囊的**子**，相对变换 = 胶囊中心 → 脚底的偏移（`BaseTranslationOffset` 就是这份偏移的缓存：`Character.cpp:191-194`，`Character.h:478`、`:526`）；
4. 其余（武器、装备、特效）挂在 **Mesh 的 socket** 上，而不是挂在 Actor 上。

---

## ⑤ 可复用数学/算法清单（含行号）

### 5.1 线性混合蒙皮（LBS）矩阵构建

```
SkinMatrix[b] = 骨骼 b 的 ComponentSpaceTransform  ×  RefBasesInvMatrix[b]
```

- CPU 侧实现：`UpdateRefToLocalMatricesInner`，`Source/Runtime/Engine/Private/SkeletalRender.cpp:357-464`
  - 逐个"required bone"取 CST 转矩阵：`:431`、`:437`（含 `checkSlow(IsRotationNormalized())`，`:430`、`:436`）
  - **隐藏骨骼的写法值得直接抄**：`ReferenceToLocal[ThisBoneIndex] = ReferenceToLocal[ParentIndex].ApplyScale(0.f)` —— 把缩放压成 0 让整棵子树的顶点塌陷到父骨原点，而不是从数组里删掉（`:393`、`:426`）
  - 最终乘逆绑定：`VectorMatrixMultiply(&RefToLocal[i], &(*RefBasesInvMatrix)[i], &RefToLocal[i])`（`:460-463`），即 `dst = invRef * cst`
- 失效防御：`RefBasesInvMatrix` 长度不匹配时整表重置为 Identity（`SkeletalRender.cpp:495-503`, `:545-553`）；`IsValidIndex` 失败时**保留 Identity 而不是写脏值**（`:377-380`，注释 `:442-445`）
- 逆绑定矩阵生成：`USkeletalMesh::CalculateInvRefMatrices`，`Source/Runtime/Engine/Private/SkeletalMesh.cpp:2836-2879`
  - `Composed = RefPoseLocal * Composed[Parent]`（`:2855-2862`）
  - 零缩放 ref pose 只**告警**不修（`:2866-2873`，注释 "Zero scale isn't allowed on ref pose"）
  - `RefBasesInvMatrix[b] = Inverse(Composed[b])`（`:2876`）
  - 取 ref pose 矩阵时会 `NormalizeRotation()`（`SkeletalMesh.cpp:5482-5489`，注释 "Make sure quaternion is normalized!"）

### 5.2 蒙皮矩阵缓存布局（`FSkeletalMeshObject`）

| 缓存 | 类型 | 位置 |
|---|---|---|
| `ReferenceToLocal`（当前帧） | `TArray<FMatrix44f>` | `SkeletalRenderGPUSkin.h`（`FDynamicSkelMeshObjectDataGPUSkin` 成员）；取值器 `SkeletalRenderGPUSkin.cpp:801-808` |
| `PreviousReferenceToLocal`（上一帧，motion vector 用） | 同上 | `SkeletalRenderGPUSkin.cpp:790-797`；更新 `UpdatePreviousRefToLocalMatrices` `SkeletalRender.cpp:526-573` |
| RayTracing 专用副表 | `ReferenceToLocalForRayTracing` | `SkeletalRenderGPUSkin.cpp:2714` |
| 每 LOD 独立的 `ActiveBoneIndices` / `RequiredBones` | `TArray<FBoneIndexType>` | `SkeletalMeshLODRenderData.h:157-159` |
| 骨骼矩阵对外查询 | `GetReferenceToLocalMatrices()` / `GetCurrentBoneTransforms()` | `SkeletalRenderGPUSkin.cpp:2431-2433`；`SkeletalRenderPublic.h:168-175` |
| 历史数据（3x4） | `GetCurrentBoneTransforms()` 返回 `TArray<FMatrix3x4>*` | `SkeletalRenderPublic.h:168-170` |

### 5.3 GPU 蒙皮 bone matrix 上传格式：**3x4，预乘 inverse bind，按 section BoneMap 重排**

- 结构：`FMatrix3x4`，**48 字节**（`Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:375` 的注释 `//FMatrix3x4 is sizeof() == 48`；同函数 `:376-378` 用它和 128B cache line 做对比）。另有 `static_assert(sizeof(ispc::FMatrix3x4) == sizeof(FMatrix3x4))`（`:122`）保证 ISPC 与 C++ 同布局
- 缓冲大小：`NumBones * sizeof(FVector4f) * 3`（`:368`），`NumBones = BoneMap.Num()`（`:360`）
- 写入：`RefToLocal.To3x4MatrixTranspose((float*)BoneMat.M)`（`:417`）或 SIMD shuffle 等价实现（`:403-415`）——**转置**存储，shader 侧按行取 3 个 float4 组 `float3x4`
- Shader 侧：
  - `#define FBoneMatrix float3x4`（`Shaders/Private/GpuSkinCommon.ush:216`）
  - `InternalGetBoneMatrix(BoneMatrices, In) = float3x4(M[In*3], M[In*3+1], M[In*3+2])`（`:218-221`）
  - **预乘 inverse bind 的证据**：上传的矩阵已经是 `invRef * cst`（§5.1），shader 只做加权和，不再做任何 bind 逆运算（`:224-241`）
  - 加权和（默认 <= 8 影响）：`W0*M0 + W1*M1 + W2*M2 + W3*M3 (+ extra 4)`（`:226-240`），`GPUSKIN_LIMIT_2BONE_INFLUENCES` 可裁到 2 影响（`:229`）
  - 无上限影响路径：`ComputeBoneMatrixWithUnlimitedInfluences`（`:243-288`），`BlendOffsetCount` 低 8 位是影响数、高位是流偏移（`:245-246`、`:249`）
- 顶点权重/索引解码：`UnpackUnorm2x16` 或 `UnpackRGBA8`（`GpuSkinCommon.ush:200-211`），`GPUSKIN_BONE_WEIGHTS_UINT16` 决定 16 bit 还是 8 bit 权重
- 顶点侧骨骼索引**也**是 section 局部（因为 buffer 只按 `BoneMap.Num()` 分配，`:360-368`）

### 5.4 顶点焊接 / 切线重建（MikkTSpace）

| 事项 | 实现 | 位置 |
|---|---|---|
| 重叠角点检测（位置焊接） | `Skeletal_FindOverlappingCorners`：先按 Z 排序，再在 `|ΔZ| <= ComparisonThreshold` 的窗口内两两比 `PointsEqual` | `Source/Developer/MeshUtilities/Private/MeshUtilities.cpp:3331-3378`（窗口剪枝 `:3364-3365`，比较 `:3370`） |
| 焊接容差默认值 | `FOverlappingThresholds`：`ThresholdPosition = UE_THRESH_POINTS_ARE_SAME(0.00002f)`、`ThresholdTangentNormal = 0.00002f`、`ThresholdUV = 0.0009765625f`（=1/1024）、`MorphThresholdPosition = 0.015f` | `Source/Runtime/Engine/Public/MeshBuild.h:13-34`；常量 `Source/Runtime/Core/Public/Math/UnrealMathUtility.h:198-201` |
| 逐分量 epsilon 比较 | `PointsEqual(V1,V2,Epsilon)`：三轴 `Abs(diff) <= Epsilon` | `MeshBuild.h:40-50` |
| UV 相等比较（导入期楔去重） | `FVertex::operator==` 用 `UVs[i].Equals(other, UE_SMALL_NUMBER)` | `SkeletalMeshLODImporterData.h:238-260` |
| 楔匹配（LOD 权重转移时） | 位置 `THRESH_POINTS_ARE_SAME` + UV0 `THRESH_UVS_ARE_SAME` + 三分量切线**精确**相等；精确匹配失败再退化到"最近点 + 最小法线夹角" | `SkeletalMeshImportUtils.cpp:533-572` |
| MikkTSpace 接入 | `SMikkTSpaceInterface` + `MikkTSpace_Skeletal_Mesh` 用户数据 | `MeshUtilities.cpp:3290-3306` |
| 切线生成分支 | `if (bUseMikktSpace) ComputeTangents_MikkTSpace(...)`，骨骼网格走 `Skeletal_ComputeTangents` | `MeshUtilities.cpp:3647`（跳过判断）、`:4005`（调用）、`:5265`（另一入口） |
| 镜像三角形不参与邻接 | `IsTriangleMirror(...)` 过滤 | `MeshUtilities.cpp:3682` |
| 邻接面顺序必须稳定 | `AdjacentFaces.Sort()` + 注释"criteria for point equality is exact, so we must ensure the exact same order" | `MeshUtilities.cpp:3690-3692` |

### 5.5 权重归一化的数值稳定处理

| 处理 | 代码 | 位置 |
|---|---|---|
| 先归一**再**过滤（因为过滤按归一值判） | 注释 + `1.f/TotalWeight` 批量乘 | `LODUtilities.cpp:91-110` |
| 二次归一（过滤后再乘一遍） | `NewInfluences[LastNewInfluenceIndex - r].Weight *= OneOverTotalWeight` | `LODUtilities.cpp:140-147` |
| 除零保护 | 只用 `if (InfluenceCount && (TotalWeight != 1.0f))`；`TotalWeight` 恒 > 0 才进来（权重已 `>= threshold`），**没有**显式 epsilon | `LODUtilities.cpp:103`、`:140` |
| 阈值常量 | `BoneWeightThreshold = 1.0f / 65535.0f`（"缩放到 16-bit 后仍非零"的最小值，**不是**魔法数） | `Source/Runtime/AnimationCore/Public/BoneWeights.h:41-45` |
| 运行期兜底归一 | `if (fabs(TotalWeight-1) > 1e-4f) InvWeight = 1/TotalWeight` | Maho 已有等价实现：`AnimationTypes.h:1801-1809`；GPU 侧 `GpuSkinningTypes.h:511-518`，常量 `KGpuSkinWeightSumEpsilon = 1.0e-4f` 见 `GpuSkinningTypes.h:69-70` |
| 零权重顶点 | 运行期"原样输出（刚性附着）" | Maho `AnimationTypes.h:1794-1800`、`GpuSkinningTypes.h:503-510`；导入期补 `Bone0/Weight1`：`LODUtilities.cpp:150-161`、`:183-212` |
| 权重按 16-bit 量化 | `MaxRawBoneWeight = 65535`，`FBoneWeight` 存 `RawWeight` | `BoneWeights.h:34-45`, `:47-80` |

### 5.6 四元数 / 双四元数（DQS）

- UE **有** `FDualQuat` 类型：`Source/Runtime/Core/Public/Math/DualQuat.h`（文件存在）。
- 但它在引擎里唯一的**实际使用者**是 Kismet 数学库的插值：
  `KismetMathLibrary.cpp:10`（`#include "Math/DualQuat.h"`）、`:727`（`(FDualQuat(NA)*(1-Alpha) + FDualQuat(NB)*Alpha).Normalized().AsFTransform(...)`）。
- **蒙皮路径没有任何 DQS 选项**：`Source/Runtime/Engine/Private` 下 grep `DualQuat` 仅命中上述 Kismet 一处；`Shaders/Private` 下 grep `DualQuat|dual_quat|DQS` **零命中**；`USkinnedMeshComponent` / `USkeletalMeshComponent` 无相关开关。
- **结论**：**DQS 未找到**。UE 5.6 的蒙皮只有 LBS（含 Skin Cache 计算着色器路径，仍是 LBS）。Maho 的 P0 不应引入 DQS；`FDualQuat` 只可作为「将来做 DQS 时可直接移植的四元数工具」列在参考清单里（`reusability = reference-only`）。

---

## ⑥ 工业避坑（UE 源码里显式处理的边界）

| # | 边界 | UE 的处理 | 位置 |
|---|---|---|---|
| 1 | 骨骼数组为空 | `RefreshBoneTransforms` 开头 `if (!GetSkeletalMeshAsset() \|\| GetNumComponentSpaceTransforms() == 0) return;` | `SkeletalMeshComponent.cpp:3373-3376` |
| 2 | 骨骼索引越界 | `GetBoneTransform` 打 `Verbose` 日志并返回 `FTransform::Identity`；`GetBoneMatrix` 返回 `FMatrix::Identity`（未注册时也返回 Identity，因为此时 `SpaceBases` 还不存在） | `SkinnedMeshComponent.cpp:2316-2320`、`:2234-2238`、`:2194-2199` |
| 3 | socket 的骨不存在 | 只把 `SocketLocal` 乘上兜底的组件变换（`SocketBoneIndex != INDEX_NONE` 不成立时不做任何叠加），**静默** | `SkinnedMeshComponent.cpp:3384-3389` + `:3368` |
| 4 | 骨骼网格没有骨 | FBX：`SortedLinks.Num() == 0` → `Error` + `return false` | `FbxSkeletalMeshImport.cpp:1050-1057` |
| 5 | 重复骨名 | 导入期两层都拦：FBX 层 O(n²) 比对后 `Error`+`return false`（`FbxSkeletalMeshImport.cpp:1080-1099`）；写 `FReferenceSkeleton` 时 `FindRawBoneIndex` 再拦一次（`SkeletalMeshImportUtils.cpp:182-187`） | 同左 |
| 6 | 多根骨骼 | `ParentIndex == INDEX_NONE` → `Error`（"We only support single root bone"） | `FbxSkeletalMeshImport.cpp:1140-1147` |
| 7 | bind pose 缺失 | 三步：① `RetrievePoseFromBindPose` 失败 → 删掉所有 pose → `CreateMissingBindPoses` 再试；② 仍失败则 `bUseTime0AsRefPose = true`（time-0 当 bind pose）；③ 部分骨骼缺 bind pose → 只 `Warning` 并列出名字 | `FbxSkeletalMeshImport.cpp:1013-1042`、`:1059-1075`、`:1170-1179`、`:1325-1328` |
| 8 | 骨骼变换含 NaN / 零缩放 | 逐分量 `FMath::IsNaN` + `FMath::IsNearlyZero(Scale)`，分别报 `Error`（**只报不改**） | `FbxSkeletalMeshImport.cpp:1233-1266` |
| 9 | ref pose 零缩放导致不可逆矩阵 | `GetScaledAxes` 三轴都近零时 `Warning`："Zero scale isn't allowed on ref pose" | `SkeletalMesh.cpp:2864-2873` |
| 10 | **非均匀缩放** | **没有**导入期防御。只在运行时 bounds 计算处回避："Can only use the PhysicsAsset to calculate the bounding box if we are not non-uniformly scaling the mesh"（`DrawScale.IsUniform()` 才允许用 PhysicsAsset 算 AABB） | `SkinnedMeshComponent.cpp:2102-2106` |
| 11 | 权重和 ≠ 1 | 导入期两次归一（`LODUtilities.cpp:103-110`, `:140-147`）；运行期 `1e-4` 容差再归一（Maho 已对齐） | 同左 |
| 12 | 单影响顶点太多（> 12） | 截断到 `MAX_TOTAL_INFLUENCES = 12` 并 `Display` 日志报告"被丢弃的最大权重"（`MaxIgnoredWeight`），不静默 | `LODUtilities.cpp:122-132`、`:170-176`；常量 `Source/Runtime/Engine/Public/GPUSkinPublicDefs.h:12` |
| 13 | 顶点完全无影响 | 补 `BoneIndex 0 / Weight 1`（注释："known to happen with certain MAX skeletal setups"）；整网格无影响则每个顶点补一条 | `LODUtilities.cpp:150-161`、`:182-212` |
| 14 | 单骨骼（rigid）网格 | 无 `eSkin` deformer 即视作 rigid：`bIsARigidMesh = true` + 直接从 mesh 节点的根骨骼递归建骨架，所有顶点权重 `1.0` 给该骨 | `FbxSkeletalMeshImport.cpp:961-966`、`:3881-3901`；`MaxBoneInfluences` 下限 1（`SkeletalMeshLODModel.cpp:248`） |
| 15 | root motion | `bNeedsValidRootMotion` 贯穿 `TickPose → TickAnimation → UpdateAnimation`（`SkeletalMeshComponent.cpp:2064`, `:2087`, `:1933`）；消费走 `ConsumeRootMotion()` / `ConsumeRootMotion_Internal(InterpAlpha)`（`:5052-5065`, `:5084`）；`ACharacter` 构造里 `SetAnimRootMotionTranslationScale(1.0f)`（`Character.cpp:94`） | 同左 |
| 16 | LOD 切换瞬间的 socket 抖动 | 三道防线：① **socket 的骨被强制纳入 RequiredBones**（`GetSocketRequiredBones` + `Socket->bForceAlwaysAnimated ? OutRequiredBones : NeededBonesForFillComponentSpaceTransforms`，`SkeletalMeshComponent.cpp:2615-2643`，关键分支 `:2639-2640`）；② 网格级 `AdditionalRequiredSockets` 名单，即使骨骼裁剪也保留（`SkeletalMesh.h:556-558`；使用点 `SkeletalMeshComponent.cpp:2621-2642`）；③ LOD 变化**先** `UpdateLODStatus` 再 TickPose/Refresh（`SkinnedMeshComponent.cpp:1757-1766`），并在 `RefreshBoneTransforms` 里 `if (!bRequiredBonesUpToDate) RecalcRequiredBones(GetPredictedLODLevel())`（`SkeletalMeshComponent.cpp:3384-3388`） | 同左 |
| 17 | `EditorOnly` socket 在 cooked build 被剔除 | **未找到**。`USkeletalMeshSocket` 无 `EditorOnly` 字段，`SocketMap` 在 `#if !WITH_EDITOR` 才构建（即 cooked 走它），但没有任何按 editor-only 标志剔除 socket 的代码。相邻的"导入期 vs 编辑器创建"区分只存在于 `UStaticMeshSocket::bSocketCreatedAtImport`（`StaticMeshSocket.h:40-47`，`WITH_EDITORONLY_DATA` 内） | `SkeletalMeshSocket.h:24-42`；`SkeletalMesh.cpp:5450-5480` |
| 18 | 组件未注册就查骨骼 | `GetBoneMatrix` / `GetBoneTransform` 都先判 `IsRegistered()` 并返回 Identity（注释："if not registered, we don't have SpaceBases yet"） | `SkinnedMeshComponent.cpp:2194-2199`、`:2244-2249` |
| 19 | 并行求值期间的陈旧 pose | `HandleExistingParallelEvaluationTask(bBlockOnTask, bPerformPostAnimEvaluation)`，阻塞与否由是否本轮要并行求值决定 | `SkeletalMeshComponent.cpp:3424-3432` |
| 20 | URO 跳帧时"上一帧骨骼"比"没有骨骼"更糟 | 缓存 `CachedBoneSpaceTransforms` / `CachedComponentSpaceTransforms` + 插值；不优化时主动 `Reset()` 缓存 | `SkeletalMeshComponent.cpp:3446-3453`、`:3731-3759` |

---

## ⑦ UE → Maho 逐字段映射与裁剪建议

### 7.1 已有类型：字段级映射

#### A. 骨骼描述

| UE | 位置 | Maho | 位置 | 结论 |
|---|---|---|---|---|
| `SkeletalMeshImportData::FBone.Name`（`FString`） | `SkeletalMeshLODImporterData.h:189` | **无对应字段** | —— | ❌ **必须新增** `FSkeletonBone.Name`（socket 的 `BoneName`、动画重定向、调试全靠它；`FSkeletonDesc` 现在只有 SoA 数组，没有名字表） |
| `FBone.ParentIndex`（int32, 0/`INDEX_NONE`=根） | `:193` | `FSkeletonDesc::ParentIndices`（`span<const uint32_t>`，`KInvalidBoneIndex`=根） | `AnimationTypes.h:435`、`:39` | ✅ 语义一致，仅哨兵值不同（0 vs 0xFFFFFFFF） |
| `FBone.BonePos.Transform`（`FTransform3f`） | `:194`, `:88-103` | `RefPosePositions/Rotations/Scales`（SoA） | `AnimationTypes.h:431-433` | ✅ 一致（Maho 拆 SoA 更好） |
| `FBone.NumChildren` / `Flags` | `:191-192` | 无 | —— | ⚠️ 可选。`NumChildren` 是 FBX 遗留调试信息；`Flags` 注释自称 "reserved" |
| `FBone.BonePos.Length/XSize/YSize/ZSize` | `:93-96` | 无 | —— | ✅ 不需要（UE 自己注释"For collision testing / debug drawing"） |
| `FReferenceSkeleton.RefBasesInvMatrix[]`（`FMatrix44f`） | `SkeletalMesh.cpp:2876` | `FSkeletonDesc::InverseBindMatrices`（`span<const FMat4>`，**可空**） | `AnimationTypes.h:437` | ✅ 语义一致。**建议默认留空**（UE 也是从 ref pose 反算，见 §2.3） |
| `USkeleton`（共享骨架资产，持 RefSkeleton + Sockets） | `Skeleton.h:379` | `FSkeletonDesc` + `FSkeletonHandle` 注册表 | `IAnimation.h:62-71` | ✅ 概念已对齐（skeleton 是共享资产） |

#### B. 蒙皮顶点与权重

| UE | 位置 | Maho | 位置 | 结论 |
|---|---|---|---|---|
| `FRawBoneInfluence {float Weight; int32 VertexIndex; int32 BoneIndex;}` | `SkeletalMeshLODImporterData.h:209-222` | `FSkinBoneInfluence {uint32 BoneIndex; float Weight;}` + 每顶点 `NumInfluences` | `AnimationTypes.h:1700-1704`、`:1711-1712` | ⚠️ **半映射**：Maho 是"每顶点定长 4 槽"，没有独立的扁平影响流，因此**没有 `VertexIndex`**。导入中间层需要扁平的 `FRawBoneInfluence` 等价物（否则无法表达"排序前"的原始数据） |
| `FVertInfluence`（float Weight / uint32 VertIndex / FBoneIndexType BoneIndex） | `:158-168` | 同上 | —— | ❌ 需新增导入期 `FImportedVertInfluence` |
| `FRawBoneInfluence.BoneIndex`（全局骨架索引） | `:213` | `FSkinBoneInfluence.BoneIndex`（全局） | `AnimationTypes.h:1702` | ✅ 一致。**但**Maho 没有 section 局部索引概念（见 D） |
| `MAX_TOTAL_INFLUENCES = 12` / `EXTRA_BONE_INFLUENCES = 8` / `MAX_INFLUENCES_PER_STREAM = 4` | `GPUSkinPublicDefs.h:12-18` | `KMaxSkinBoneInfluences = 4`（"frozen skinning contract"） | `AnimationTypes.h:48` | ⚠️ **裁剪决策点**：Maho 固定 4。若 P0 只做角色，4 够用；若要吃 LOD0 高模（UE 默认 8），需扩到 8 —— 这会同时改 `FSkinVertex`、`FGpuSkinSourceVertex`（80B 布局）、GLSL、以及 CPU golden 的所有断言 |
| 权重 16-bit 量化 + `BoneWeightThreshold = 1/65535` | `BoneWeights.h:34-45` | 无量化（float 直存） | `AnimationTypes.h:1703` | ⚠️ 可移植"阈值常量"这一条语义（导入期丢权重用它），不必移植量化存储 |
| 顶点位置/法线/切线/UV/Color（`FSoftSkinVertex`） | `Source/Runtime/Engine/Public/SkeletalMeshTypes.h:56-88`（定义）+ `SkeletalMeshLODModel.h:61`（section 持有） | `FSkinVertex {Position, Normal, Influences[4], NumInfluences}` | `AnimationTypes.h:1707-1713` | ❌ **缺 Tangent / 切线手性 / UV0 / Color**。UE 的 `FSoftSkinVertex` 字段是：`Position` / `TangentX` / `TangentY` / `TangentZ`（`FVector4f`，w 存手性）/ `UVs[MAX_TEXCOORDS]` / `Color` / `InfluenceBones[12]`（uint16）/ `InfluenceWeights[12]`（uint16）（`SkeletalMeshTypes.h:58-72`）。而 Maho 的 GPU 记录里**有** `Tangent`（`GpuSkinningTypes.h:103`），当前只能由调用方外部补（`MakeGpuSkinSourceVertex` 的 `Tangent` 形参，`:273-274`）→ **必须新增** `FSkinVertex::Tangent`（`FVec4`，w=手性）否则蒙皮网格无法画法线贴图 |

#### C. Socket（**Maho 完全缺失**）

| UE | 位置 | Maho | 结论 |
|---|---|---|---|
| `USkeletalMeshSocket` 整个类型 | `SkeletalMeshSocket.h:13-126` | 无（全仓 grep：只有网络 `SOCKET` 与相机 `SocketWorld` 命名，语义无关） | ❌ **必须新增** `FSkeletalSocketDesc` |
| `SocketName`（`FName`） | `:25` | 无 | ❌ 新增（Maho 无 `FName`，用 `std::string` 或 interned id） |
| `BoneName`（`FName`） | `:28` | 无 | ❌ 新增（依赖 §7.1-A 的骨骼名表） |
| `RelativeLocation`（`FVector`） | `:31` | 无 | ❌ 新增（**注意单位**：UE 厘米，Maho 米 ⇒ ×0.01） |
| `RelativeRotation`（`FRotator`） | `:34` | 无 | ❌ 新增（Maho 内部建议直接存 `FQuat`，避免欧拉往返误差） |
| `RelativeScale`（`FVector`） | `:37` | 无 | ❌ 新增 |
| `bForceAlwaysAnimated`（`bool`） | `:42` | 无 | ❌ 新增，**但只在 Maho 实现"骨骼裁剪/LOD 裁骨"后才有意义**。P0 若不裁骨，可先置 true 永不读 |
| `USkeletalMesh::Sockets` + `USkeleton::Sockets` 双归属 | `SkeletalMesh.h:2395`；`Skeleton.h:379` | 无 | ❌ 新增。**建议裁剪成一套**：`FSkeletonDesc::Sockets`（共享）+ 可选的 mesh 覆盖表；不做 UObject 复制 |
| socket 查找优先级（mesh 先于 skeleton） | `SkeletalMesh.cpp:5315-5345`, `:5450-5480` | 无 | ❌ 新增（若只做一套则不需要优先级，但要写清"没有第二套"） |

#### D. Section / LOD / BoneMap（**Maho 完全缺失**）

| UE | 位置 | Maho | 结论 |
|---|---|---|---|
| `FSkelMeshSection.BoneMap`（`TArray<FBoneIndexType>`，局部→全局） | `SkeletalMeshLODModel.h:75`；`SkeletalMeshLODRenderData.h:68` | 无 | ❌ **必须新增** `FSkinSection {FirstIndex, NumTriangles, MaterialIndex, BoneMap[]}` |
| `FSkelMeshSection.MaxBoneInfluences`（per-section，默认 4） | `SkeletalMeshLODModel.h:81`, `:135` | 只有全局常量 4 | ❌ 新增 per-section（否则无法表达"LOD3 只有 1 影响"这类优化） |
| `FSkelMeshSection.bUse16BitBoneIndex` | `:84`；判定 `SkeletalMeshLODModel.cpp:288-305` | 无 | ⚠️ Maho GPU 侧是 **4×uint8**（`GpuSkinningTypes.h:106`, `:52-55`），骨骼上限 256。**没有 16-bit 路径** ⇒ 骨架 > 256 骨必须显式拒绝（`IsGpuSkinSourceVertexRepresentable`，`:251-265` 已有） |
| `Section.SoftVertices`（`FSoftSkinVertex`，含局部骨索引） | `SkeletalMeshLODModel.h:61` | `FSkinVertex`（全局骨索引） | ⚠️ 语义差异：UE 存局部，Maho 存全局。若不做 per-section 调色板，全局索引更简单；若做，`FSkinVertex` 必须标"索引域" |
| `FSkeletalMeshLODRenderData.ActiveBoneIndices` / `RequiredBones` | `SkeletalMeshLODRenderData.h:157-159` | 无 | ❌ 新增（LOD 裁骨与 socket 保骨都依赖它） |
| `FSkeletalMeshImportData`（导入中间层）整体 | `SkeletalMeshLODImporterData.h:327-459` | **无导入中间层**（AssimpImporter 直接写静态 `.masset`，`IAssimpImporter.h:102-103`） | ❌ **必须新增** Maho 自己的 `FImportedSkinMesh`（Points/Wedges/Faces/Influences/Bones/PointToRawMap） |

#### E. 组件与变换层级

| UE | 位置 | Maho | 结论 |
|---|---|---|---|
| `USceneComponent.AttachParent` + `AttachSocketName` + `RelativeTransform` | `SceneComponent.h:256`, `:4741-4744`（`SetAttachSocketName`） | `FTransformComponent {Position, RotationEuler, Scale}` —— **无父、无 socket** | ❌ **必须新增** 层级/挂载组件（`ParentEntity` + `ParentSocketId` + `RelativeTransform`），否则"武器挂 socket"无处落地 |
| `USceneComponent::bUseAttachParentBound` | `SceneComponent.h:256` | 无 | ⚠️ 可选 |
| `USkeletalMeshComponent`（骨骼网格渲染实体） | `SkeletalMeshComponent.h` 全文 | **无**。只有 `FMeshRenderComponent`（静态 mesh + 材质槽） | ❌ **必须新增** `FSkeletalMeshRenderComponent`（骨架句柄 + mesh 句柄 + 每帧蒙皮矩阵版本号 + LOD） |
| `LeaderPoseComponent` / `LeaderBoneMap` | `SkinnedMeshComponent.h:289`, `:468` | 无 | ⚠️ P0 可不做；P1 做（多 mesh 共享一套骨骼是角色装备的刚需） |
| `EVisibilityBasedAnimTickOption` | `SkinnedMeshComponent.h:93-113` | 无 | ⚠️ P0 可硬编码"总是刷新"；P1 再做 |
| `bRecentlyRendered`（tick 降级依据） | `SkinnedMeshComponent.cpp:1754` | 无（Maho 无"最近渲染时间"概念） | ⚠️ 需要 Render 侧提供"上一帧是否可见"，或先不做 |
| `ACharacter` 的"胶囊 + 移动 + Mesh 三件套" | `Character.cpp:76-133` | **有移动**（`FCharacterMovementState/Config`，`IPhysics.h:435-461`），**无胶囊组件、无 Mesh 子实体、无层级** | ⚠️ 移动算法已有；缺的是"角色 = 实体(胶囊根) + 子实体(骨骼网格)"这一层装配 |
| `FCharacterMovementConfig.CapsuleRadius/HalfHeight`（米制 0.38/0.90） | `IPhysics.h:437-438` | 已有 | ✅ 与 UE 的 34/88cm 等价（0.34/0.88）——注意 Maho 默认略胖（0.38 vs 0.34） |
| `ACharacter::BaseTranslationOffset`（Mesh 相对胶囊的偏移缓存） | `Character.h:478`；写入 `Character.cpp:191-194` | 无 | ❌ 新增（"胶囊中心 → 脚底"的偏移是 Mesh 相对变换的唯一来源） |

#### F. 动画序列

| UE | 位置 | Maho | 结论 |
|---|---|---|---|
| `UAnimSequence`（骨架 + 曲线 + 通知 + root motion） | `AnimSequence` 相关（本报告未展开） | `FAnimSequenceDesc {SequenceId, Skeleton, LengthSeconds, bLooping, bExtractRootMotion, RootBoneIndex, BoneTracks, Notifies}` | `AnimationTypes.h:541-550` | ✅ 已覆盖 UE 的同类语义（含 root motion 抽取开关） |
| `UAnimMontage` | —— | `FMontageAssetDesc` + `IAnimationService` 的 montage 虚函数 | `IAnimation.h:162-205` | ✅ 已有，且注册/播放归属在**服务**而非组件（与 UE 的"montage 在 AnimInstance 上"不同层但等价） |

#### G. GPU 蒙皮 ABI 对比（重要差异）

| 维度 | UE 5.6 | Maho | 影响 |
|---|---|---|---|
| 每骨矩阵 | `FMatrix3x4`（48B，**转置**存储，已预乘 invBind） | `FMat4`（64B，`BuildSkinningMatrices` 输出 `World * InverseBind`） | Maho 多 16B/骨，带宽 +33%。**若骨数 < 256、角色数少，P0 可接受**；P1 应加 3x4 压缩 |
| 调色板规模 | per-section `BoneMap.Num()` | 全骨架（`Desc.BoneCount <= 256`） | Maho 每 dispatch 传全骨架矩阵；section 化后可按 section 切片 |
| 骨骼索引 | 8 或 16 bit（`bUse16BitBoneIndex`） | 固定 `4 × uint8` | 见 §7.1-D |
| 权重 | 8 或 16 bit（`GPUSKIN_BONE_WEIGHTS_UINT16`） | `float` ×4（`BoneWeights` 是 `FVec4`） | Maho 更占带宽但更精确；CPU golden 对齐容易 |
| 影响数 | 4 / 8 / 12（按 platform + 设置） | 固定 4 | 见 §7.1-B |
| 顶点记录 | 位置在静态 VB，蒙皮在 VS 里做（vertex factory） | 计算着色器**预蒙皮**成 `FGpuSkinnedVertex`（含 prev 位置） | Maho 多一次全顶点写回，但换来 motion vector 零额外 pass —— 这是 Maho 的**优势**，不要为对齐 UE 而改 |
| 上一帧 | `PreviousBoneMatrices` 独立 buffer（`GpuSkinCommon.ush:555-566`） | `PrevPosition` 写在同一条顶点记录里（`GpuSkinningTypes.h:151-152`） | 同上 |

### 7.2 Maho 必须新增的字段/类型清单（汇总）

**类型级（现在完全没有）**
1. `FSkeletonBone`（或 `FSkeletonDesc::BoneNames`）：骨骼名字表 —— socket/重定向/调试的**前置依赖**。
2. `FImportedSkinMesh` + `FImportedVertInfluence` + `FImportedBone`：导入中间层（对应 `FSkeletalMeshImportData`）。
3. `FSkinSection`：`FirstIndex` / `NumTriangles` / `MaterialIndex` / `BoneMap[]` / `MaxBoneInfluences` / `bUse16BitBoneIndex`。
4. `FSkeletalSocketDesc`：`Name` / `BoneName` / `RelativeTransform`（TRS）/ `bForceAlwaysAnimated`。
5. `FAttachmentComponent`（或 `FTransformComponent` 扩字段）：`ParentEntity` / `ParentSocketId` / `RelativeTransform`。
6. `FSkeletalMeshRenderComponent`：骨架句柄 + mesh 句柄 + LOD 索引 + 蒙皮矩阵版本号。
7. `FSkeletalMeshLodDesc`：`Sections[]` + `ActiveBoneIndices` + `RequiredBones`（socket 保骨需要）。

**字段级（类型已有但缺字段）**
8. `FSkinVertex::Tangent`（`FVec4`，w=手性）+ 可选 `UV0`（蒙皮网格要贴图/法线贴图就必须有）。
9. `FSkeletonDesc::BoneNames`（`span<const std::string_view>` 或 name id 表）。
10. `FCharacterMovementConfig` → 角色装配层需要 `MeshRelativeOffset`（`BaseTranslationOffset` 等价物，`FVec3`）。

**语义级（类型有、契约需补）**
11. `FSkeletonDesc::InverseBindMatrices` 的**生成器**：从 ref pose 反算（UE 做法，`SkeletalMesh.cpp:2836-2879`），而不是要求导入器提供。
12. 单位换算常量：FBX/glTF 的资产单位 → 米（UE 是 → 厘米，`InterchangeGltfPrivate.h:24`；Maho 是米，需 1/100）。
13. 权重归一/截断/零权重兜底的**导入期**实现（Maho 目前只有运行期兜底）。
14. **姿势双缓冲 + 生效闸门**：`readable`/`editable` 两份 CST 与 palette，flip 后置 `bBonePoseValid`（等价 UE `FlipEditableSpaceBases` + `bHasValidBoneTransform`，`SkinnedMeshComponent.cpp:4732-4773`）。这是"渲染线程读上一帧、GT 写这一帧"唯一干净的解法。
15. **socket 求值的陈旧检测**：`TryGetSocketTransform` 需要 `FrameNumber` / `bStale` 输出（UE 无此概念，只能靠调用方遵守 tick 顺序 —— 见 §6 #3、§4.2）。

---

## ⑧ P0 最小实现清单（按依赖排序 + 验收断言）

> 排序原则：**后者只依赖前者**。每条都给出「验收断言」，可以直接写成 `MahoSandbox` 的用例。
> 单位/坐标约定沿用 Maho 既有红线：**米 / 弧度 / 秒 / 四元数 (X,Y,Z,W) / 左手 Z-up +X 前方**（与 UE 同手性，仅单位差 100）。

### P0-1 导入中间层与单位归零

**内容**：新增 `FImportedSkinMesh`（`Points` / `Wedges` / `Faces` / `Influences` / `Bones` / `PointToRawMap` / `NumTexCoords`），由 `AssimpImporter` 产出，**不写 UE 那套 UObject**。
- 参照字段与语义：`SkeletalMeshLODImporterData.h:327-354`（容器）、`:225-281`（`FVertex` 楔）、`:106-156`（`FTriangle`）、`:209-222`（影响）、`:187-205`（`FBone`）。
- 单位：`aiScene` 顶点 × `Options.UniformScale`（`IAssimpImporter.h:41`）；Maho 米制，UE 厘米 ⇒ `*0.01`。**不要**引入 FBX 的"SDK 自动换算"（那要求绑 FBX SDK，`FbxMainImport.cpp:1570-1576` 是 UE 专属做法）。
- UV：沿用 Maho 现有 `bFlipUVs`（`IAssimpImporter.h:37`），与 UE 的 `V = 1 - uv1`（`FbxSkeletalMeshImport.cpp:3742`）语义一致，**但要写死并加断言**。

**验收断言**
- A1.1 一个已知 8 顶点 cube 导入后 `Points.size() == 8`、`Wedges.size() >= 24`（UE 同款行为：`FMeshInfo` 注释 "a value of 8 for a cube… NOT the number of render vertices"，`SkeletalMeshLODImporterData.h:51`）。
- A1.2 1 米立方体导入后 `Points` 的 AABB 边长 == `1.0f ± 1e-5`（不是 100）。
- A1.3 `PointToRawMap.size() == Points.size()`（UE 的硬 check，`FbxSkeletalMeshImport.cpp:764`）。

### P0-2 骨骼层级 + 名字表 + 逆绑定矩阵

**内容**：
- 从 `FImportedSkinMesh.Bones` 建 `FSkeletonDesc`（`ParentIndices` / `RefPosePositions` / `RefPoseRotations` / `RefPoseScales`）+ **新增 `BoneNames`**。
- **单根强制**（UE：`FbxSkeletalMeshImport.cpp:1140-1147`）。
- **重复骨名拒绝**（UE 两层拦截：`:1080-1099`、`SkeletalMeshImportUtils.cpp:182-187`）。
- `InverseBindMatrices` 由 ref pose 反算：`Composed[b] = RefPose[b] * Composed[parent]`，`Inv = Inverse(Composed)`（`SkeletalMesh.cpp:2852-2877`）。**不要**从 DCC 的 `inverseBindMatrices` 直接吃（那会与 ref pose 不一致，glTF 路径 UE 也不吃，见 §2.3）。

**验收断言**
- A2.1 `FSkeletonDesc::IsValid()` 为 true（已有 cycle/单根/长度校验，`AnimationTypes.h:445-501`）。
- A2.2 对每个 bone：`InvBind[b] * Composed[b] ≈ Identity（1e-5）`。
- A2.3 ref pose 里存在零缩放时**告警并保留**（对齐 UE `SkeletalMesh.cpp:2864-2873`），且 `IsValid()` 仍为 true。
- A2.4 两根同名骨 → 导入返回 false + 错误码（不是静默改名）。

### P0-3 权重归一 / 截断 / 零权重兜底（导入期）

**内容**：在中间层做，**顺序不能错**（UE 是"先归一 → 再过滤 → 再二次归一 → 再补洞"）：
1. 排序 `(VertIndex, -Weight, BoneIndex)`（`LODUtilities.cpp:65-79`）；
2. 每顶点归一（`:103-110`）；
3. 丢 `Weight < 1/65535`（`BoneWeights.h:45`）与超出上限的影响（`LODUtilities.cpp:170-176`）；
4. 二次归一（`:140-147`）；
5. 无影响的顶点补 `Bone0/Weight1`（`:150-161`、`:183-212`）。

**验收断言**
- A3.1 每个顶点的 `Σw == 1 ± 1e-6`（除非是补洞的 `Weight=1` 顶点）。
- A3.2 一个 13 影响顶点 → 保留 4（Maho 上限），且**被丢弃的最大权重**记录在诊断里（对齐 UE 的 `MaxIgnoredWeight` 日志，`:122-132`）。
- A3.3 一个全零权重顶点 → `Influences[0] = {Bone 0, 1.0f}`，不产生 NaN 位置。
- A3.4 幂等性：对已归一数据再跑一遍，`memcmp` 前后一致（Maho 的 bit-identical 红线）。

### P0-4 Section + BoneMap + 局部/全局映射

**内容**：按材质切 section，并为每 section 建 `BoneMap`（局部→全局），把 `FSkinVertex` 的骨索引改写成 section 局部。
- 参照：`SkeletalMeshTools.cpp:526-580`（骨块切分 + `AddUnique` 建表 + 就地改写 `:591-598`）、`SkeletalMeshBuilder.cpp:551-555`（构建期重映射）、`SkeletalMeshLODModel.cpp:245-283`（影响左压稠密）。
- **P0 可以不做骨块切分**（一个材质一个 section，`BoneMap = ActiveBoneIndices`），但**必须**把 `BoneMap` 这层结构留出来，否则 P1 加切分要推倒重来。

**验收断言**
- A4.1 每个 section：`BoneMap` 无重复、所有值 < 骨骼总数。
- A4.2 对每个顶点每个影响：`GlobalBone = Section.BoneMap[Vertex.Influences[i].BoneIndex]` 能还原出导入期的全局骨索引。
- A4.3 `Section.MaxBoneInfluences == max(该 section 顶点的非零影响数)`（对齐 `SkeletalMeshLODModel.cpp:281`）。
- A4.4 局部骨索引 > 255 时导入拒绝并报错（Maho 是 8-bit 布局，`GpuSkinningTypes.h:52-55`；UE 此处会切 16-bit，`SkeletalMeshLODModel.cpp:298-302`——**这正是两条引擎必须分叉的地方，要在文档里写明不是 bug**）。

### P0-5 骨骼名查找 + Socket 资产层

**内容**：新增 `FSkeletalSocketDesc` 与 skeleton 级 socket 表；
- 字段对齐 §3.1 表（`Name` / `BoneName` / `RelativeLocation`(m) / `RelativeRotation`(quat) / `RelativeScale` / `bForceAlwaysAnimated`）。
- 加 socket 时校验：`BoneName` 必须存在（UE：`SkeletalMesh.cpp:5262-5266`）；`Name` 必须唯一（`:5243-5251`）；`BoneName` 为空则落到 0 号骨（`:5258-5261`）。
- 查找 API：`TryFindSocket(Name, out Desc)` + `TryFindSocketIndex(Name, out BoneIndex)`，**明确返回 bool**（不要 UE 的三级静默降级）。

**验收断言**
- A5.1 空 `BoneName` → 落到 root bone，且 `BoneName` 被写回为根骨名。
- A5.2 不存在的骨名 → `AddSocket` 返回 false，socket 表不变。
- A5.3 同名 socket → 返回 false（不覆盖）。
- A5.4 名字既是 socket 又是骨骼时，**socket 优先**（对齐 UE `FindSocketInfo` 先查 socket，`SkeletalMesh.cpp:5361-5372`）。

### P0-6 Socket 世界变换求值

**内容**：`TryGetSocketTransform(Entity, SocketId, ESpace, out FTransform)`
- 公式：`SocketWorld = SocketLocal * CST[b] * ComponentToWorld`（§3.3）。
- `ESpace`：`World` / `Component` / `Actor` / `ParentBoneSpace` 四档（对齐 `ERelativeTransformSpace`，`SceneComponent.h:45-57`；注意 `ParentBoneSpace` 对 socket 就是返回 `SocketLocal` 本身，`SkinnedMeshComponent.cpp:3378-3382`）。
- 反向依赖：**必须在骨骼刷新之后调用**；建议 API 带 `FrameNumber` 参数或返回 `bStale`（比 UE 的静默旧数据好）。

**验收断言**
- A6.1 恒等姿势（ref pose）下，socket 的 `Relative=Identity` ⇒ `SocketWorld == BoneWorld`（1e-6）。
- A6.2 socket 不存在 → 返回 false + 错误码（**不是**组件变换）。
- A6.3 socket 存在但骨头索引 `INDEX_NONE` → 返回 false（UE 这里是静默只给组件变换，`SkinnedMeshComponent.cpp:3384-3389`；Maho 要好于 UE）。
- A6.4 父骨存在时 `ParentBoneSpace` 的结果 == `SocketWorld.GetRelativeTransform(BoneWorld)`（1e-5）。

### P0-7 场景层级 / 挂载组件

**内容**：新增 `FAttachmentComponent { ParentEntity, ParentSocketId, RelativeTransform }`（或给 `FTransformComponent` 加 `ParentEntity` + `ParentSocketId`）。
- 语义：`ComponentToWorld = RelativeTransform * Parent->ResolveSocketTransform(ParentSocketId)`，**每帧重算**（UE：`SceneComponent.h:1241`）。
- 挂载 API：`AttachChild(Child, Parent, SocketId, EAttachmentRule{KeepRelative,KeepWorld,SnapToTarget})`，规则语义照 §3.5 表（`SceneComponent.cpp:2668-2726`）。
- **禁止**"每帧 Attach"：偏移用 `SetRelativeTransform` 表达。

**验收断言**
- A7.1 `SnapToTarget` 后子实体 relative == Identity。
- A7.2 `KeepWorld` 后子实体世界变换不变（1e-5）。
- A7.3 父骨骼旋转 90° 后，子实体世界位置自动跟随（无需重新 Attach）——这是"挂一次"的核心断言。
- A7.4 父 socket 变换在骨骼刷新前/后不同 ⇒ 子实体跟随的是**刷新后**的值（用一个测试钩子记录求值帧号）。
- A7.5 层级深度 N 的一次更新是 O(N) 且无栈溢出（拒绝环：`ParentEntity == 自己` 或成环 → 返回 false）。

### P0-8 骨骼网格渲染组件 + 一帧求值顺序

**内容**：`FSkeletalMeshRenderComponent { SkeletonHandle, MeshHandle, LodIndex, BoneMatrixRevision }`。
一帧顺序（严格对齐 `SkinnedMeshComponent.cpp:1747-1799`）：

```
Step(World):
  for each entity in 拓扑序:
    1. TickMovement        // 胶囊变换（已有 StepCharacterMovement）
    2. TickAnimInstance    // 采样/混合 → local pose（IAnimationService）
    3. RefreshBoneTransforms // local pose → CST[]（+ LOD 裁骨）
    4. BuildSkinningMatrices // CST × InvBind → palette（已有 AnimationTypes.h:1677-1697）
    5. UpdateWorldTransform  // ComponentToWorld = Relative × ParentSocketTransform
    6. CollectDrawable       // 提交 palette + section 列表
```

关键点：**第 5 步不能早于第 3 步**（否则父 socket 是旧姿势）；**第 4 步的 palette 版本号必须与第 6 步一致**（否则渲染用上一帧骨骼，UE 用 `CurrentBoneTransformRevisionNumber` 表达，`SkinnedMeshComponent.h:378-391`）。

**双缓冲闸门（强烈建议一起做，成本极低）**：CST / palette 各准备 **两份**（readable / editable），第 3 步写 editable，收尾时一次 flip 并置 `bBonePoseValid`；所有读取方（socket 求值、渲染提交）只读 readable 并检查该标志。这就是 UE 的 `FlipEditableSpaceBases` + `bHasValidBoneTransform`（`SkinnedMeshComponent.cpp:4732-4747`、`:4749-4773`）在做的事——它把"渲染线程还在读上一帧、GT 已经在写这一帧"这件事变成一个显式的指针交换，而不是靠"没人会在中间读"的假设。

**验收断言**
- A8.1 暂停世界（dt=0）时连续两帧的 palette `memcmp == 0`。
- A8.2 角色移动 1 米后，网格顶点世界位置整体平移 1 米（1e-4）。
- A8.3 第 5 步使用第 3 步的输出：构造一个"父 socket 每帧随机抖动"的用例，断言子实体世界变换与**本帧** socket 一致（而不是上一帧）。
- A8.4 未有骨骼网格组件时 `RefreshBoneTransforms` 早退不崩（对齐 `SkeletalMeshComponent.cpp:3373-3376`）。
- A8.5 在第 3 步与 flip 之间调用 socket 求值，必须返回 `bStale = true`（或返回上一帧值并置标志）——**禁止**静默返回半更新状态。

### P0-9 LOD / 裁骨（**可延后，但接口要留**）

**内容**：`FSkeletalMeshLodDesc { Sections[], ActiveBoneIndices[], RequiredBones[] }`；LOD 切换时 `RecalcRequiredBones`，并把 **socket 的骨强制纳入 RequiredBones**（`SkeletalMeshComponent.cpp:2615-2643`，尤其 `:2639`）。
**为什么现在就要留**：否则 P1 加 LOD 时会重演 UE 踩过的"socket 抖动"（骨骼被裁 → socket 的 `CST` 变 Identity → 武器瞬移到原点）。

**验收断言**
- A9.1 一个 `bForceAlwaysAnimated = true` 的 socket，其骨在**所有** LOD 的 `RequiredBones` 里。
- A9.2 LOD0 → LOD3 切换那一帧，socket 世界变换与切换前差 < 1e-4（允许姿态变化，不允许跳变）。
- A9.3 `bForceAlwaysAnimated = false` 时，骨被裁的 LOD 上该 socket 返回 false（而不是错误位置）。

### P0-10 角色装配（组件所有权）

**内容**：角色 = 胶囊根实体（`FCharacterMovementState` 已有）+ 子实体（`FSkeletalMeshRenderComponent` + `FAttachmentComponent{Parent=胶囊, Socket=None, Relative=MeshOffset}`）。
- `MeshOffset` = "胶囊中心 → 脚底"（UE `BaseTranslationOffset`，`Character.h:478`）。
- 移动组件不驱动 Mesh，Mesh 只跟随胶囊。
- 武器 = 再一层子实体，`Parent = Mesh`, `ParentSocketId = HandR`。

**验收断言**
- A10.1 角色站在地面上时，`Mesh` 的脚部（root bone）世界 Y ≈ 胶囊底 + 0（1e-3）。
- A10.2 跳跃 1 米后，武器世界位置相对 Mesh 的手骨不变（1e-4）。
- A10.3 删除 Mesh 子实体后移动仍正常（组件解耦）。
- A10.4 同一骨架的两个角色实例共享 `FSkeletonHandle`，但各有一份 pose（用 handle 的 generation 拒绝串用）。

---

## 附：可复用清单（供 `reusableMathAndAlgorithms` 交叉引用）

| 名称 | UE 文件:行 | 可复用级别 | 说明 |
|---|---|---|---|
| LBS 蒙皮矩阵 `invRef * cst` | `SkeletalRender.cpp:357-464` | **direct-port** | 含"隐藏骨 ApplyScale(0)"与 Identity 兜底 |
| 逆绑定矩阵反算 | `SkeletalMesh.cpp:2836-2879` | **direct-port** | 从 ref pose 组合再求逆 |
| 权重归一/截断/补洞 | `LODUtilities.cpp:62-213` | **direct-port** | 顺序是契约 |
| 权重阈值常量 `1/65535` | `BoneWeights.h:41-45` | **direct-port** | 语义常量，不是魔法数 |
| 位置焊接（Z 排序 + 窗口） | `MeshUtilities.cpp:3331-3378` | **direct-port** | O(n·k)，k 由容差决定 |
| 重叠容差默认值 | `MeshBuild.h:13-34` + `UnrealMathUtility.h:198-201` | **direct-port** | 0.00002 / 0.00002 / 1/1024 / 0.015 |
| 16-bit 骨骼索引判定 | `SkeletalMeshLODModel.cpp:288-305` | **reference-only** | Maho 是 8-bit 布局，只需"超限拒绝" |
| Section 骨块切分装箱 | `SkeletalMeshTools.cpp:526-599` | **adapt-interface** | 算法可移植，但 Maho 目前无 per-section 调色板 |
| GPU 3x4 转置上传 | `GPUSkinVertexFactory.cpp:353-424` | **adapt-interface** | Maho 现在传 4x4，压缩是 P1 |
| shader 加权骨骼矩阵 | `GpuSkinCommon.ush:216-288` | **adapt-interface** | 数学一致，语法 GLSL 需转 |
| Socket 变换链 | `SkinnedMeshComponent.cpp:3364-3428` + `SkeletalMesh.cpp:7114-7117` | **direct-port** | 公式 + 四档语义 |
| 挂载规则三态 | `SceneComponent.cpp:2668-2726` + `EngineTypes.h:60-79` | **direct-port** | 语义表 |
| `ComponentToWorld = Rel × ParentSocket` | `SceneComponent.h:1232-1250` | **direct-port** | "挂一次"的全部秘密 |
| Socket 保骨（防 LOD 抖动） | `SkeletalMeshComponent.cpp:2615-2643` | **adapt-interface** | 依赖 RequiredBones 机制 |
| `FDualQuat` | `Core/Public/Math/DualQuat.h` | **reference-only** | 引擎蒙皮不用它；未找到 DQS 开关 |

---

### 报告自检（纪律项）

- 所有架构结论均带 `路径:行号`；`FFbxSkinningImport` / `EditorOnly` / `ESocketTransformSpace` / `BoneNames` 字段 / DQS 蒙皮开关 —— **明确标注「未找到」**，未做任何推测性描述。
- 未对 UE 三个只读目录做任何写操作；未编译、未执行 git；本报告是唯一落盘文件。
- 未修改 Maho 任何源码；所有 Maho 引用均为只读读取。