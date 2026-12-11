/// @file
/// @brief Maho 大世界分区的纯值类型与枚举：双精度向量 / 包围盒、128 位实体 GUID、网格规格、Cell
///        身份与描述、流送源、数据层、LWC 原点状态与诊断统计。
///
/// 这份头文件是**冻结契约**的一部分（`docs/WORLD_PARTITION_ARCHITECTURE.md` §3.1）：
///   - 只允许在末尾追加枚举值与结构体字段，并同步 bump `KWorldPartitionSchemaVersion`；
///   - 只依赖 C++ 标准库 + `<Math/IMath.h>`。**零** ECS / Asset / Reflect / Archive / RHI / Render /
///     平台 SDK 依赖 —— 这一层是纯机制决策器，不认识实体、资产、文件系统与线程池。
///   - 命名红线：所有分类枚举与分类字段一律 `Type` 后缀；本文件不含任何被禁标识符。
///
/// 单位：**米**。这是与 UE（厘米）的第一个显式分歧，所有长度常量必须除以 100 后重新做精度论证。
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief 分区 Schema 版本（`.mworld` / `.mcell` 头部共用）。追加字段必须 +1。
///
/// v2（Wave 2C / W2C.2）：`FCellDescriptor` 追加 `HlodLayerIndex` / `ProxyCellKey` / `bHlodProxy`，
/// `FWorldPartitionStats` 追加 HLOD / LevelInstance / 原点重定诊断字段，并新增
/// `EHlodLayerType` / `FHlodLayerDesc` / `FInstanceAssetKey` / `FPackedInstanceCluster` /
/// `FLevelInstanceDesc` / `FLevelInstancePackStats` / `FWorldOriginRebaseEvent`。
inline constexpr std::uint32_t KWorldPartitionSchemaVersion = 2;

/// @brief LWC 渲染 tile 边长（米）= 2^14。单源真值：C++ / GLSL `MAHO_TILE_SIZE` / `.mcell` 头部共用。
inline constexpr double KWorldPartitionTileSize = 16384.0;

/// @brief tile 内最大相对偏移（米）= tile / 2。f32 在此处的 ulp 恰为 2^-10 m ≈ 0.98 mm。
inline constexpr double KWorldPartitionMaxRelativeOffset = 8192.0;

/// @brief 卸载迟滞比例：`UnloadRange = LoadingRange * (1 + 该值)`，防边缘抖动。
inline constexpr double KWorldPartitionUnloadHysteresisRatio = 0.25;

/// @brief 是否启用迟滞的单一判据（0 = 关闭迟滞）。
[[nodiscard]] constexpr double UnloadRangeOf(double LoadingRange, double HysteresisRatio) noexcept
{
	return (LoadingRange > 0.0) ? LoadingRange * (1.0 + (HysteresisRatio > 0.0 ? HysteresisRatio : 0.0))
								: 0.0;
}

/// @brief 双精度三维向量（D1 Simulation 域的坐标类型，米）。
///
/// `IMath.h` 只提供 f32 的 `FVec3`（GPU / 相对坐标域），而 LWC 的绝对坐标域必须是 f64：在 200 km
/// 尺度上 f32 的 ulp 已是 0.0156 m，远超"毫米级不抖动"的目标。因此这里定义纯值 POD，并提供与
/// `FVec3` 之间的显式转换。
struct FVec3d
{
	double X = 0.0;
	double Y = 0.0;
	double Z = 0.0;

	constexpr FVec3d() noexcept = default;
	constexpr FVec3d(double InX, double InY, double InZ) noexcept
		: X(InX)
		, Y(InY)
		, Z(InZ)
	{
	}

	[[nodiscard]] constexpr FVec3d operator+(const FVec3d& Rhs) const noexcept
	{
		return FVec3d{ X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z };
	}

	[[nodiscard]] constexpr FVec3d operator-(const FVec3d& Rhs) const noexcept
	{
		return FVec3d{ X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z };
	}

	[[nodiscard]] constexpr FVec3d operator-() const noexcept
	{
		return FVec3d{ -X, -Y, -Z };
	}

	[[nodiscard]] constexpr FVec3d operator*(double Scalar) const noexcept
	{
		return FVec3d{ X * Scalar, Y * Scalar, Z * Scalar };
	}

	[[nodiscard]] constexpr FVec3d operator/(double Scalar) const noexcept
	{
		return FVec3d{ X / Scalar, Y / Scalar, Z / Scalar };
	}

	constexpr FVec3d& operator+=(const FVec3d& Rhs) noexcept
	{
		X += Rhs.X;
		Y += Rhs.Y;
		Z += Rhs.Z;
		return *this;
	}

	constexpr FVec3d& operator-=(const FVec3d& Rhs) noexcept
	{
		X -= Rhs.X;
		Y -= Rhs.Y;
		Z -= Rhs.Z;
		return *this;
	}

	[[nodiscard]] constexpr bool operator==(const FVec3d& Rhs) const noexcept
	{
		return X == Rhs.X && Y == Rhs.Y && Z == Rhs.Z;
	}

	[[nodiscard]] constexpr bool operator!=(const FVec3d& Rhs) const noexcept
	{
		return !(*this == Rhs);
	}

	[[nodiscard]] constexpr double Dot(const FVec3d& Rhs) const noexcept
	{
		return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z;
	}

	[[nodiscard]] constexpr double LengthSq() const noexcept
	{
		return X * X + Y * Y + Z * Z;
	}

	[[nodiscard]] double Length() const noexcept
	{
		return std::sqrt(LengthSq());
	}

	[[nodiscard]] FVec3d Normalized() const noexcept
	{
		const double LengthValue = Length();
		if (!(LengthValue > 0.0))
		{
			return FVec3d{};
		}
		const double Inverse = 1.0 / LengthValue;
		return FVec3d{ X * Inverse, Y * Inverse, Z * Inverse };
	}

	[[nodiscard]] bool IsFinite() const noexcept
	{
		return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z);
	}

	/// @brief 显式降为相对坐标域（D2）的 f32：**只允许**在已减去 `WorldOrigin` 之后调用。
	[[nodiscard]] constexpr FVec3 ToFloat() const noexcept
	{
		return FVec3{ static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z) };
	}

	/// @brief 由相对坐标域的 f32 显式提升（尚未加回 `WorldOrigin`）。
	[[nodiscard]] static constexpr FVec3d FromFloat(const FVec3& Value) noexcept
	{
		return FVec3d{ static_cast<double>(Value.X), static_cast<double>(Value.Y),
			static_cast<double>(Value.Z) };
	}
};

/// @brief 轴对齐双精度包围盒（米，绝对坐标）。
struct FBox3d
{
	FVec3d Min{};
	FVec3d Max{};

	constexpr FBox3d() noexcept = default;

	constexpr FBox3d(const FVec3d& InMin, const FVec3d& InMax) noexcept
		: Min(InMin)
		, Max(InMax)
	{
	}

	/// @brief `Min <= Max` 逐分量成立且三个分量都有限。
	[[nodiscard]] bool IsValid() const noexcept
	{
		return Min.IsFinite() && Max.IsFinite() && Min.X <= Max.X && Min.Y <= Max.Y && Min.Z <= Max.Z;
	}

	[[nodiscard]] constexpr FVec3d Center() const noexcept
	{
		return FVec3d{ (Min.X + Max.X) * 0.5, (Min.Y + Max.Y) * 0.5, (Min.Z + Max.Z) * 0.5 };
	}

	[[nodiscard]] constexpr FVec3d Extent() const noexcept
	{
		return FVec3d{ Max.X - Min.X, Max.Y - Min.Y, Max.Z - Min.Z };
	}

	[[nodiscard]] constexpr bool Contains(const FVec3d& Point) const noexcept
	{
		return Point.X >= Min.X && Point.X <= Max.X && Point.Y >= Min.Y && Point.Y <= Max.Y
			&& Point.Z >= Min.Z && Point.Z <= Max.Z;
	}

	/// @brief 闭区间相交（贴面算相交）；AABB 的"正体积相交"用 `OverlapsStrictly`。
	[[nodiscard]] constexpr bool Intersects(const FBox3d& Rhs) const noexcept
	{
		return Min.X <= Rhs.Max.X && Max.X >= Rhs.Min.X && Min.Y <= Rhs.Max.Y && Max.Y >= Rhs.Min.Y
			&& Min.Z <= Rhs.Max.Z && Max.Z >= Rhs.Min.Z;
	}

	/// @brief 正体积相交：贴面 / 贴棱 / 贴角都**不算**冲突，允许相邻区域无缝拼接。
	[[nodiscard]] constexpr bool OverlapsStrictly(const FBox3d& Rhs) const noexcept
	{
		return Min.X < Rhs.Max.X && Max.X > Rhs.Min.X && Min.Y < Rhs.Max.Y && Max.Y > Rhs.Min.Y
			&& Min.Z < Rhs.Max.Z && Max.Z > Rhs.Min.Z;
	}

	/// @brief 点到盒（闭）的平方距离：点在盒内为 0。
	[[nodiscard]] constexpr double DistanceSqTo(const FVec3d& Point) const noexcept
	{
		const double Dx = (Point.X < Min.X) ? (Min.X - Point.X)
						 : ((Point.X > Max.X) ? (Point.X - Max.X) : 0.0);
		const double Dy = (Point.Y < Min.Y) ? (Min.Y - Point.Y)
						 : ((Point.Y > Max.Y) ? (Point.Y - Max.Y) : 0.0);
		const double Dz = (Point.Z < Min.Z) ? (Min.Z - Point.Z)
						 : ((Point.Z > Max.Z) ? (Point.Z - Max.Z) : 0.0);
		return Dx * Dx + Dy * Dy + Dz * Dz;
	}

	/// @brief 点到盒（闭）的距离。
	[[nodiscard]] double DistanceTo(const FVec3d& Point) const noexcept
	{
		return std::sqrt(DistanceSqTo(Point));
	}

	void Encapsulate(const FBox3d& Rhs) noexcept
	{
		Min.X = (Rhs.Min.X < Min.X) ? Rhs.Min.X : Min.X;
		Min.Y = (Rhs.Min.Y < Min.Y) ? Rhs.Min.Y : Min.Y;
		Min.Z = (Rhs.Min.Z < Min.Z) ? Rhs.Min.Z : Min.Z;
		Max.X = (Rhs.Max.X > Max.X) ? Rhs.Max.X : Max.X;
		Max.Y = (Rhs.Max.Y > Max.Y) ? Rhs.Max.Y : Max.Y;
		Max.Z = (Rhs.Max.Z > Max.Z) ? Rhs.Max.Z : Max.Z;
	}
};

static_assert(std::is_trivially_copyable_v<FVec3d> && sizeof(FVec3d) == 24,
	"FVec3d must stay a 24-byte POD (D1 authoring / wire layout)");
static_assert(std::is_trivially_copyable_v<FBox3d> && sizeof(FBox3d) == 48,
	"FBox3d must stay a 48-byte POD (D1 authoring / wire layout)");

/// @brief 128 位实体身份（`{High, Low}`，与 `FAssetGuid` 的内存形状一致但语义独立）。
///
/// 文本形式是 32 位小写十六进制、无分隔符；解析器同时接受 UUID 拼写（`-` 被跳过）。哈希是
/// 确定性的 SplitMix 混合，因此同一个 GUID 在任何进程 / 任何遍历顺序下都给出同一个桶。
struct FEntityGuid
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return High != 0 || Low != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FEntityGuid&) const noexcept = default;

	[[nodiscard]] constexpr bool operator!=(const FEntityGuid&) const noexcept = default;

	/// @brief 全序：`(High, Low)` 字典序，使任何容器迭代顺序都是确定的。
	[[nodiscard]] constexpr bool operator<(const FEntityGuid& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}

	/// @brief 确定性哈希（`std::map` / 审计键用；不依赖 `std::hash` 的实现）。
	[[nodiscard]] constexpr std::uint64_t Hash() const noexcept
	{
		std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull
			^ (Low + 0x7F4A7C159E3779B9ull + (High << 6) + (High >> 2));
		Mixed ^= Mixed >> 30;
		Mixed *= 0xBF58476D1CE4E5B9ull;
		Mixed ^= Mixed >> 27;
		Mixed *= 0x94D049BB133111EBull;
		Mixed ^= Mixed >> 31;
		return Mixed;
	}

	/// @brief 32 位小写十六进制文本。
	[[nodiscard]] std::string ToString() const
	{
		static constexpr char KDigits[] = "0123456789abcdef";

		std::string Text;
		Text.reserve(32);
		for (const std::uint64_t Half : { High, Low })
		{
			for (int Shift = 60; Shift >= 0; Shift -= 4)
			{
				Text.push_back(KDigits[(Half >> Shift) & 0x0Full]);
			}
		}
		return Text;
	}

	/// @brief 解析 32 位十六进制（可带 `-` 分隔符）。`false` 时 `Out` 不被修改。
	[[nodiscard]] static bool Parse(std::string_view Text, FEntityGuid& Out) noexcept
	{
		std::uint64_t Halves[2] = { 0, 0 };
		std::size_t   Digits    = 0;

		for (const char Character : Text)
		{
			if (Character == '-')
			{
				continue;
			}

			std::uint64_t Nibble = 0;
			if (Character >= '0' && Character <= '9')
			{
				Nibble = static_cast<std::uint64_t>(Character - '0');
			}
			else if (Character >= 'a' && Character <= 'f')
			{
				Nibble = static_cast<std::uint64_t>(Character - 'a') + 10ull;
			}
			else if (Character >= 'A' && Character <= 'F')
			{
				Nibble = static_cast<std::uint64_t>(Character - 'A') + 10ull;
			}
			else
			{
				return false;
			}

			if (Digits >= 32)
			{
				return false;
			}
			Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
			++Digits;
		}

		if (Digits != 32)
		{
			return false;
		}
		Out.High = Halves[0];
		Out.Low  = Halves[1];
		return true;
	}

	/// @brief 由名称 + salt 确定性派生一个 GUID（测试 / 无 guid 的合成文档用；绝不使用随机数）。
	[[nodiscard]] static FEntityGuid FromName(std::string_view Name, std::uint64_t Salt = 0) noexcept
	{
		const auto Mix = [](std::uint64_t Value) noexcept -> std::uint64_t
		{
			Value ^= Value >> 30;
			Value *= 0xBF58476D1CE4E5B9ull;
			Value ^= Value >> 27;
			Value *= 0x94D049BB133111EBull;
			Value ^= Value >> 31;
			return Value;
		};

		std::uint64_t HashLow  = 14695981039346656037ull;
		std::uint64_t HashHigh = 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull;
		for (const char Character : Name)
		{
			const std::uint64_t Byte = static_cast<std::uint64_t>(static_cast<unsigned char>(Character));
			HashLow  = (HashLow ^ Byte) * 1099511628211ull;
			HashHigh = (HashHigh ^ Byte) * 1099511628211ull;
		}
		HashLow ^= Salt;
		HashHigh += Salt * 0x9E3779B97F4A7C15ull;

		FEntityGuid Result;
		Result.High = Mix(HashHigh);
		Result.Low  = Mix(HashLow);
		if (!Result.IsValid())
		{
			Result.Low = 1; // 全零表示"未设置"，一次（天文尺度下不可能的）碰撞被轻推离开哨兵
		}
		return Result;
	}
};

/// @brief `std::unordered_map` 哈希器（确定性，跨 DLL 一致）。
struct FEntityGuidHasher
{
	[[nodiscard]] std::size_t operator()(const FEntityGuid& Guid) const noexcept
	{
		return static_cast<std::size_t>(Guid.Hash() ^ (Guid.Hash() >> 32));
	}
};

/// @brief Cell 的加载类型：决定它是否受流送源距离影响。
enum class ECellLoadType : std::uint8_t
{
	Spatial      = 0, ///< 受源形状求交驱动（绝大多数）
	AlwaysLoaded = 1, ///< 顶层单格或标记常驻；永不卸载
	NonSpatial   = 2, ///< 不参与空间求交，由数据层 / 内容包显式驱动
};

/// @brief Cell 生命周期五态。
///
/// `Loading` / `Unloading` 是**可观测的过渡态**：`Loading` 由 `UpdateStreaming` 请求加载后进入，
/// `NotifyCellLoaded` 把它推进到 `Loaded`；`Unloading` 只在卸载回调执行期间可见（回调返回后即为
/// `Unloaded`）。把过渡态建模出来是为了让"每帧预算闸门"可测：一帧只能推进有限步。
enum class ECellStateType : std::uint8_t
{
	Unloaded  = 0,
	Loading   = 1,
	Loaded    = 2,
	Activated = 3,
	Unloading = 4,
};

/// @brief 网格语义分级（不是精度分级）：决定默认 cellSize / loadingRange 与 Cook 优先级。
enum class EGridType : std::uint8_t
{
	SmallProps = 0, ///< 小物件 / 生态散布（默认 64 m / 128 m）
	MainArch   = 1, ///< 主建筑与地形块（默认 256 m / 512 m）
	Landmark   = 2, ///< 地标与远景（默认 1024 m / 2048 m）
	Custom     = 3, ///< 项目自定义规格
};

/// @brief 数据层运行时状态（配置意图，不是物理状态）。
enum class EDataLayerStateType : std::uint8_t
{
	Unloaded  = 0,
	Loaded    = 1,
	Activated = 2,
};

/// @brief 租约类型。
enum class ELeaseType : std::uint8_t
{
	Region = 0, ///< 空间区域租约（AABB）
	Entity = 1, ///< 实体租约（单个 GUID）
};

/// @brief 写冲突分类（供上层映射为类型化错误，**禁止**静默覆盖）。
enum class ELeaseConflictType : std::uint8_t
{
	None          = 0,
	HeldByOther   = 1, ///< 目标被他人租约覆盖（`OutConflict` 回填持有者）
	StaleRevision = 2, ///< `ExpectedRevision` 过期（乐观并发拦截）
	InvalidArgument = 3, ///< 参数非法（空 ActorId / 非法盒 / 未初始化）
};

/// @brief 流送源形状。
enum class EStreamingSourceShapeType : std::uint8_t
{
	Sphere = 0, ///< 全向球（默认）
	Sector = 1, ///< 水平扇形（`SectorAngleDegrees < 180` 才有意义）
};

/// @brief 一套网格规格。层数由 `LevelCount` 显式给出（v1 不做世界包围盒闭式推导）。
struct FGridDesc
{
	std::string  Name;
	EGridType    GridType     = EGridType::MainArch;
	double       CellSize     = 256.0; ///< 米；层 L 的格边长 = CellSize * 2^L
	double       LoadingRange = 512.0; ///< 米；建议 2 * CellSize
	double       OriginX      = 0.0;   ///< 网格对齐原点（米，double）
	double       OriginY      = 0.0;
	std::int32_t LevelCount   = 1;     ///< 分辨率层数，[1, 32]
	std::int32_t Priority     = 0;     ///< 网格整体优先级偏置（越小越优先）
};

/// @brief 层 L 的格边长。
[[nodiscard]] inline double GridCellSizeAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
	if (!(Grid.CellSize > 0.0) || Level < 0 || Level > 31)
	{
		return Grid.CellSize;
	}
	return Grid.CellSize * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

/// @brief Cell 的稳定身份：`(GridIndex, Level, CoordX, CoordY)` 全序。
struct FCellKey
{
	std::uint32_t GridIndex = 0;
	std::int32_t  Level     = 0;
	std::int64_t  CoordX    = 0;
	std::int64_t  CoordY    = 0;

	[[nodiscard]] constexpr bool operator==(const FCellKey&) const noexcept = default;

	[[nodiscard]] constexpr bool operator!=(const FCellKey&) const noexcept = default;

	/// @brief 全序（网格 → 层 → Y → X）：任何容器迭代 / 排序 / 序列化都是确定的。
	[[nodiscard]] constexpr bool operator<(const FCellKey& Rhs) const noexcept
	{
		if (GridIndex != Rhs.GridIndex)
		{
			return GridIndex < Rhs.GridIndex;
		}
		if (Level != Rhs.Level)
		{
			return Level < Rhs.Level;
		}
		if (CoordY != Rhs.CoordY)
		{
			return CoordY < Rhs.CoordY;
		}
		return CoordX < Rhs.CoordX;
	}

	[[nodiscard]] constexpr std::uint64_t Hash() const noexcept
	{
		const std::uint64_t Grid = static_cast<std::uint64_t>(GridIndex);
		const std::uint64_t Lev  = static_cast<std::uint64_t>(static_cast<std::uint32_t>(Level));
		// 两个 64 位坐标各取一个互不相同的奇数乘子，再做一次 SplitMix 收尾。
		std::uint64_t Mixed = (static_cast<std::uint64_t>(CoordX) * 0x9E3779B97F4A7C15ull)
			^ (static_cast<std::uint64_t>(CoordY) * 0xC2B2AE3D27D4EB4Full) ^ (Grid << 32) ^ Lev;
		Mixed ^= Mixed >> 30;
		Mixed *= 0xBF58476D1CE4E5B9ull;
		Mixed ^= Mixed >> 27;
		Mixed *= 0x94D049BB133111EBull;
		Mixed ^= Mixed >> 31;
		return Mixed;
	}
};

/// @brief Cell 描述：第 3 层做求交与状态判定所需的全部信息（不含任何实体 / 资产语义）。
struct FCellDescriptor
{
	FCellKey      Key{};
	FBox3d        Bounds{};          ///< 格几何（米，绝对 double）
	/// @brief 该 cell 归属的数据层位掩码（bit = `FDataLayerDesc::LayerBit`，完整 0..63 共 64 位）。
	///
	/// @note Wave 0 (W0.6)：原为 `std::uint32_t`，与 `FDataLayerDesc::LayerBit` 文档允许的 `[0, 63]` 自相
	///       矛盾，`Bit >= 32` 的层被求值器与桥接层**静默跳过**（配置正确、运行期却永不生效）。升级为
	///       `std::uint64_t` 后 `LayerBit = 0..63` 全部可表达；`>= 64` 在注册期被明确拒绝并告警。
	std::uint64_t DataLayerMask = 0;
	std::uint32_t InstanceCount = 0; ///< 预估实例数（供预算与统计）
	std::uint32_t ActionCount   = 0; ///< 预估交互实体数
	std::int32_t  Priority      = 0; ///< cell 级优先级偏置（越小越优先）
	ECellLoadType LoadType      = ECellLoadType::Spatial;

	// ── Wave 2C / W2C.2（APPEND-ONLY，全部带安全默认值）────────────────────────────────────────
	//
	// HLOD 分层归属。注册时只需填 `HlodLayerIndex`：`WorldPartitionService::RegisterCell` 会推导出
	// `ProxyCellKey` 并**自动注册**代理 cell（层链 `ParentLayerName` 上每一层各一个），因此调用方
	// 永远不需要自己算代理 key。`LoadType != Spatial` 的 cell 不参与 HLOD（常驻/非空间 cell 没有
	// "远景代理"的语义）。

	/// @brief 本 cell 归属的 HLOD 层下标（`-1` = 不参与 HLOD）。
	std::int32_t HlodLayerIndex = -1;

	/// @brief 代表本 cell 的 HLOD 代理 cell key。
	///
	/// 自代理哨兵：`ProxyCellKey == Key` 表示"没有上层代理"。普通 cell 与服务合成的顶层代理 cell
	/// 都取这个值；`FindCell` 返回的描述**永远**是归一化后的（绝不会留下"未设置"的歧义 key）。
	///
	/// 注册时留成 `FCellKey{}`（全零）即视为"未指定"，服务会推导成
	/// `ComputeHlodProxyCellKey(Key, HlodLayerIndex)`；显式填了其它值则必须与推导结果一致，否则
	/// `RegisterCell` 拒绝注册（绝不静默覆盖调用方的意图）。
	FCellKey ProxyCellKey{};

	/// @brief `true` = 本 cell 是服务合成的 HLOD 代理 cell（不是世界内容 cell）。
	bool bHlodProxy = false;
};

/// @brief 一个流送源（玩家摄像机、Agent 观察点、自动化跑图机位……）。
struct FStreamingSourceDesc
{
	std::string                Name;
	FVec3d                     Location{};
	EStreamingSourceShapeType  ShapeType = EStreamingSourceShapeType::Sphere;
	double                     Radius    = 0.0; ///< 米；`<= 0` 表示沿用所属网格的 `LoadingRange`
	double                     SectorAngleDegrees = 180.0; ///< `>= 180` 视为全向
	double                     FacingYawDegrees   = 0.0;   ///< 度，仅扇形有意义
	bool                       bActivate = true; ///< `false` 时源只要求 `Loaded`（预加载）
	std::int32_t               Priority   = 0;
};

/// @brief 一套数据层规格。`ParentName` 构成父链，有效状态取父链 `min`。
struct FDataLayerDesc
{
	std::string         Name;
	std::string         ParentName;
	std::uint32_t       LayerBit = 0; ///< [0, 63]
	EDataLayerStateType InitialStateType = EDataLayerStateType::Activated;
	bool                bIsExternalCap   = false; ///< `true` 时作为子层状态天花板
	std::int32_t        Priority         = 0;
};

/// @brief LWC 原点状态（D1 绝对原点 + 相对坐标转换）。
///
/// 这是**唯一**的 `{绝对 double, 相对 f32}` 转换点：`ToRelativeFloat` 必须恰好在减去原点之后做一次
/// f32 收窄，`ToAbsoluteDouble` 是该减法的逆。任何其它地方自行 `static_cast<float>(abs)` 都会在
/// 200 km 尺度上引入 0.0156 m 的量化误差。
struct FWorldOriginState
{
	FVec3d        Origin{};
	double        TileSize        = KWorldPartitionTileSize;
	double        RebaseThreshold = KWorldPartitionMaxRelativeOffset * 0.5;
	std::uint64_t RebaseCount     = 0;

	/// @brief 绝对（D1）→ 相对（D2）。`Absolute - Origin` 在 double 域完成，然后收窄一次。
	[[nodiscard]] constexpr FVec3 ToRelativeFloat(const FVec3d& Absolute) const noexcept
	{
		return FVec3{ static_cast<float>(Absolute.X - Origin.X),
			static_cast<float>(Absolute.Y - Origin.Y),
			static_cast<float>(Absolute.Z - Origin.Z) };
	}

	/// @brief 相对（D2）→ 绝对（D1）。先升到 double 再加回原点（顺序反了就是精度全丢）。
	[[nodiscard]] constexpr FVec3d ToAbsoluteDouble(const FVec3& Relative) const noexcept
	{
		return FVec3d{ Origin.X + static_cast<double>(Relative.X),
			Origin.Y + static_cast<double>(Relative.Y),
			Origin.Z + static_cast<double>(Relative.Z) };
	}
};

/// @brief 分区运行时诊断快照（`GetStats`）。
struct FWorldPartitionStats
{
	std::uint32_t GridCount      = 0;
	std::uint32_t CellCount      = 0;
	std::uint32_t UnloadedCount  = 0;
	std::uint32_t LoadingCount   = 0;
	std::uint32_t LoadedCount    = 0;
	std::uint32_t ActivatedCount = 0;
	std::uint32_t UnloadingCount = 0;

	std::uint32_t LastLoadCount       = 0;
	std::uint32_t LastActivateCount   = 0;
	std::uint32_t LastDeactivateCount = 0;
	std::uint32_t LastUnloadCount     = 0;
	std::uint32_t HysteresisRetainedCount = 0;
	std::uint32_t PendingCount        = 0;
	std::uint32_t DataLayerEpoch      = 0;

	std::uint64_t UpdateCount = 0;
	double        WorldOriginX = 0.0;
	double        WorldOriginY = 0.0;
	double        WorldOriginZ = 0.0;
	double        TileSize     = KWorldPartitionTileSize;
	std::uint64_t RebaseCount  = 0;

	// ── Wave 2C / W2C.2（APPEND-ONLY）──────────────────────────────────────────────────────────

	std::uint32_t HlodLayerCount          = 0; ///< 已注册的 HLOD 层数
	std::uint32_t HlodProxyCellCount      = 0; ///< 服务合成的代理 cell 总数（含全部层链）
	std::uint32_t HlodProxyActivatedCount = 0; ///< 当前可见的代理 cell 数
	std::uint32_t HlodProxyLoadedCount    = 0; ///< 当前已加载但不可见的代理 cell 数
	std::uint32_t LastHlodActivateCount   = 0; ///< 上一帧激活的代理数
	std::uint32_t LastHlodDeactivateCount = 0; ///< 上一帧取消的代理数
	std::uint32_t HlodFailoverCount       = 0; ///< 代理↔真身切换累计次数（双向）
	std::uint32_t HlodRollbackCount       = 0; ///< 激活失败后回滚代理/真身的次数（零空洞保证）

	std::uint32_t LevelInstanceCount  = 0; ///< 已注册的 LevelInstance 数
	std::uint32_t PackedClusterCount  = 0; ///< 全部 LevelInstance 归并出的集群总数
	std::uint32_t PackedInstanceCount = 0; ///< 全部 LevelInstance 的源实例总数
	std::uint32_t PackedDroppedCount  = 0; ///< 无法归并（无网格身份）而被丢弃的实例数

	std::uint64_t OriginRebaseEventSequence = 0; ///< 事件环里最新的序号（0 = 还没产生过事件）
	std::uint32_t OriginRebaseEventCount    = 0; ///< 事件环当前保留的事件数
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2C / W2C.2 — HLOD 分层、LevelInstance 集群聚合、LWC 原点重定事件（APPEND-ONLY）
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// 这一节只增加**纯值**类型：没有一个函数触碰 ECS / 资产 / 文件系统 / GPU，因此第 3 层的
// "纯机制 + 零运行时依赖" 红线仍然成立。三个机制的语义（实现见 `Private/StreamingStateMachine`、
// `Private/WorldPartitionService`、`Public/WorldPartition/LevelInstancePacker.h`）：

//   - **HLOD 分层（对齐 UE 5.6 `UHLODLayer` 的运行时模型）**：一个 HLOD 层就是"把若干源 cell 合并
//     成更粗的代理 cell"的一档精度。层有 `CellSize`（代理 cell 的边长）与 `LoadingRange`（代理的
//     可见半径，典型 5 km），`ParentLayerName` 再往上叠一档更粗的层（UE 的 HLOD1 → HLOD2）。源
//     cell 只声明自己属于哪一层，代理 cell 与其层链由服务自动推导并注册。
//   - **LevelInstance 集群聚合（对齐 `APackedLevelActor`）**：同一个 LevelInstance 里成百上千个
//     `(MeshKey, MaterialKey)` 相同的静态摆件被归并成**一条** `FPackedInstanceCluster` 记录（实例
//     变换压成相对集群原点的 f32 三元组），注册 / 卸载按集群批量进行。
//   - **LWC 原点重定事件（对齐 UE `WorldOriginLocation` 变更广播，但零 Delegate）**：每次重定产生
//     一条 `FWorldOriginRebaseEvent` 进有界环，任意消费者用自己的 `std::uint64_t` 游标
//     `ReadOriginRebaseEvents(Cursor)` 独立收取 —— Physics / Navigation / AI / Audio 各持一个游标，
//     谁也不会"偷走"别人的事件。

/// @brief 128 位实例资产身份（网格 / 材质）。
///
/// 语义与 `FAssetGuid` 独立（第 3 层不认识资产层），内存形状一致（`{High, Low}`），因此第 4 层可以
/// 零成本桥接。归并键就是 `(MeshKey, MaterialKey)` 这一对。
struct FInstanceAssetKey
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }

	[[nodiscard]] constexpr bool operator==(const FInstanceAssetKey&) const noexcept = default;

	[[nodiscard]] constexpr bool operator!=(const FInstanceAssetKey&) const noexcept = default;

	/// @brief 全序：`(High, Low)` 字典序（归并分组与输出顺序都靠它保持确定性）。
	[[nodiscard]] constexpr bool operator<(const FInstanceAssetKey& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}

	[[nodiscard]] constexpr std::uint64_t Hash() const noexcept
	{
		std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull ^ (Low + 0x7F4A7C159E3779B9ull);
		Mixed ^= Mixed >> 30;
		Mixed *= 0xBF58476D1CE4E5B9ull;
		Mixed ^= Mixed >> 27;
		Mixed *= 0x94D049BB133111EBull;
		Mixed ^= Mixed >> 31;
		return Mixed;
	}
};

/// @brief `std::unordered_map` 哈希器（确定性，跨 DLL 一致）。
struct FInstanceAssetKeyHasher
{
	[[nodiscard]] std::size_t operator()(const FInstanceAssetKey& Key) const noexcept
	{
		return static_cast<std::size_t>(Key.Hash() ^ (Key.Hash() >> 32));
	}
};

/// @brief HLOD 层的生成方式（对齐 UE 5.6 `EHLODLayerType`；编辑器专属的 `Custom` 不入运行时）。
enum class EHlodLayerType : std::uint8_t
{
	Instancing      = 0, ///< 同构实例化（最省内存的一档，典型小摆件）
	MergedMesh      = 1, ///< 合并网格（UE 的 MeshMerge）
	SimplifiedMesh  = 2, ///< 简化网格（UE 的 MeshSimplify）
	ApproximateMesh = 3, ///< 近似网格（UE 的 MeshApproximate，最省三角形的一档）
};

/// @brief 一个 HLOD 层规格。
///
/// `CellSize` 是**目标**边长：服务把它映射到源网格的某一层（`Level` 满足
/// `grid.CellSize * 2^Level >= CellSize`），因此代理 cell 永远落在网格自己的多尺度坐标里，
/// 空间哈希 / 距离排序 / 预算闸门全部复用，无需第二套索引。
struct FHlodLayerDesc
{
	std::string    Name;
	std::string    ParentLayerName; ///< 更粗的上一层（空 = 顶层）；构成 HLOD1 → HLOD2 的层链
	EHlodLayerType LayerType = EHlodLayerType::Instancing;
	double         CellSize     = 1024.0; ///< 代理 cell 目标边长（米），必须 > 0
	double         LoadingRange = 5000.0; ///< 代理可见半径（米），必须 > 0（典型 5 km）
	std::string    GridName;              ///< 聚合哪个源网格的全部 cell（空 = 任意网格的第一个匹配层）
	std::int32_t   Priority = 0;          ///< 代理 cell 的优先级偏置（越小越优先）
};

/// @brief 一条待归并的静态网格摆放（`PackLevelInstanceClusters` 的输入）。
struct FLevelInstancePlacement
{
	FInstanceAssetKey MeshKey{};
	FInstanceAssetKey MaterialKey{};
	FVec3d            Translation{};
	FVec3d            RotationEulerRadians{};
	FVec3d            Scale{ 1.0, 1.0, 1.0 };
	/// @brief 可选：源实体身份（只用于确定性排序的决胜项与追踪；不参与归并键）。
	FEntityGuid       EntityGuid{};
};

/// @brief 归并后的一个实例化集群：同 `(MeshKey, MaterialKey)` 的全部摆放共享这一条记录。
///
/// 存的是**相对集群原点的 f32 变换**：`Origin` 是 D1 绝对坐标（double），`RelativeTranslations`
/// 是相对它的 f32，因此 200 km 处依然只有毫米级量化误差，同时每实例只花 3 × 12 B。
struct FPackedInstanceCluster
{
	FInstanceAssetKey MeshKey{};
	FInstanceAssetKey MaterialKey{};
	FVec3d            Origin{}; ///< 集群局部原点（D1 绝对坐标，米）
	std::vector<FVec3> RelativeTranslations;
	std::vector<FVec3> RelativeRotations; ///< 弧度（旋转与原点无关，但仍按实例保存）
	std::vector<FVec3> RelativeScales;

	[[nodiscard]] std::uint32_t InstanceCount() const noexcept
	{
		return static_cast<std::uint32_t>(
			std::min({ RelativeTranslations.size(), RelativeRotations.size(), RelativeScales.size() }));
	}

	/// @brief 三个数组等长且非空（一条集群必须至少代表一个实例）。
	[[nodiscard]] bool IsValid() const noexcept
	{
		return !RelativeTranslations.empty() && RelativeTranslations.size() == RelativeRotations.size()
			&& RelativeTranslations.size() == RelativeScales.size();
	}

	/// @brief 第 `Index` 个实例的绝对位置（D1）—— 与 `ToRelative` 严格互逆。
	[[nodiscard]] FVec3d AbsoluteTranslation(std::uint32_t Index) const noexcept
	{
		if (Index >= InstanceCount())
		{
			return Origin;
		}
		const FVec3& Relative = RelativeTranslations[Index];
		return FVec3d{ Origin.X + static_cast<double>(Relative.X),
			Origin.Y + static_cast<double>(Relative.Y),
			Origin.Z + static_cast<double>(Relative.Z) };
	}
};

/// @brief 一个 LevelInstance（对标 `ALevelInstance` / `APackedLevelActor`）的描述。
///
/// 它既是"这个嵌套关卡被放在世界的哪里"，也是"它里面被归并成了哪些集群"。`Clusters` 由
/// `Maho::PackLevelInstanceClusters`（header-only，纯 CPU）从 `FLevelInstancePlacement` 列表生成。
struct FLevelInstanceDesc
{
	FEntityGuid   InstanceGuid{};
	std::string   Name;
	std::string   GridName;
	std::uint64_t DataLayerMask = 0;
	FVec3d        Translation{};
	FVec3d        RotationEulerRadians{};
	FVec3d        Scale{ 1.0, 1.0, 1.0 };
	FBox3d        Bounds{}; ///< 世界包围盒（米，D1）；非法时服务用 Translation 推导一个退化盒
	std::uint32_t SourceInstanceCount = 0; ///< 归并前的实例数（压缩率分母）
	std::uint32_t Revision            = 0;
	std::vector<FPackedInstanceCluster> Clusters;
};

/// @brief 归并统计与压缩率（`IGameWorld` 诊断、验收单测与 HUD 都吃这一个结构）。
struct FLevelInstancePackStats
{
	std::uint32_t SourceInstanceCount   = 0;
	std::uint32_t ClusterCount          = 0;
	std::uint32_t PackedInstanceCount   = 0;
	std::uint32_t DistinctMeshCount     = 0;
	std::uint32_t DistinctMaterialCount = 0;
	std::uint32_t DroppedInstanceCount  = 0;
	/// @brief `SourceInstanceCount / ClusterCount`（集群数为 0 时为 1.0，绝不除零）。
	double CompressionRatio = 1.0;
};

/// @brief LWC 原点重定事件（事件环里的一条纯值记录）。
///
/// `Sequence` 从 1 起进程内单调递增（`Reset` 也**不**复用旧序号），游标语义见
/// `IWorldPartitionService::ReadOriginRebaseEvents`。
struct FWorldOriginRebaseEvent
{
	std::uint64_t Sequence    = 0;
	FVec3d        OldOrigin{};
	FVec3d        NewOrigin{};
	FVec3d        Delta{}; ///< `NewOrigin - OldOrigin`（D1 绝对域；相对坐标消费者必须加上它）
	FVec3d        Focus{}; ///< 触发这次重定的视点
	std::uint64_t RebaseCount = 0; ///< 重定后的累计次数（`FWorldOriginState::RebaseCount`）
};

} // namespace Maho
