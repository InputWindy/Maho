/// @file
/// @brief `Material.SsboCapacityContract` -- R7A's capacity ABI: the unified `MaterialParamSSBO` must
///        describe >= 1024 material instances (it used to stop at 64), the CPU region map and the emitted
///        `std430` declaration must be ONE set of numbers, and the N+1-th instance must be the first one
///        refused.
///
/// WHY A CPU-ONLY CASE CAN GRADE THIS (R0): the capacity, the region layout, the declaration TEXT and the
/// slot allocator all live in the header-only `Material/MaterialSsboCapacity.h`, which is exactly what the
/// run time (`FMaterialParamBuffer`) and the GLSL emitter (`MaterialGlslEmitter`) consume. There is no
/// device, no RHI and no `Material.dll` in this process, so a green row here means the MECHANISM is
/// right -- not that one GPU happened to accept it.
///
/// The four asserted contracts (R7A acceptance list):
///   1. the four region offsets are self-consistent: contiguous, `CustomData` 16-byte aligned, no hidden
///      padding, and `BufferBytes == CustomDataOffset + instances * 64`;
///   2. the per-instance quota is not below the pre-R7A ABI (16 `vec4` / 4 texture references) -- and the
///      measured worst case on this machine (11 `vec4` / 4 textures) still fits with headroom;
///   3. every array length in the emitted declaration text equals the constant it is derived from, AND the
///      byte extent those lengths imply is the CPU's own region extent (a `std430` `vec4[N]` is `N*16`
///      bytes, `uint[M]` is `M*4`), which is the only thing that stops the CPU and the shader from
///      agreeing by accident;
///   4. exactly `KMaterialSsboMaxInstances` slots are handed out and the NEXT allocation is refused --
///      including instance 64 and instance 1024, the two numbers that used to be (or were planned as) a
///      ceiling.
///
/// The compile-time half of 1 and 2 is a `static_assert` (it must fail the BUILD, not a run); the text and
/// allocator halves are real run-time assertions over what a shader compiler and the run time really see.
#include "TestFramework.h"

#include <Material/MaterialSsboCapacity.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The compile-time half: capacities, quota floor and the region map
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief R7A floor: 1024 instances minimum, and the historical 64 must stay broken by a wide margin.
static_assert(Maho::KMaterialSsboMaxInstances >= 1024u,
	"R7A: >= 1024 instances (the measured 313-town peak is 109, the full factory library 1089); anything "
	"smaller re-introduces the 64-instance class of bug");
static_assert(Maho::KMaterialSsboMaxInstances > 64u,
	"the historical 64-instance ceiling must stay broken");
/// @brief The per-instance quota may never fall below the pre-R7A ABI (`16` vec4 / `4` textures).
static_assert(Maho::KMaterialSsboParamVec4PerInstance >= 16u,
	"one instance must keep at least the legacy 16 vec4 rows (64 scalar slots)");
static_assert(Maho::KMaterialSsboTextureRefsPerInstance >= 4u,
	"one instance must keep at least the legacy 4 texture references");
/// @brief ... and it must EXCEED the measured worst case, not merely equal it.
static_assert(Maho::KMaterialSsboParamVec4PerInstance > 11u,
	"the measured worst master on this machine needs 11 vec4; the quota must leave headroom above it");
static_assert(Maho::KMaterialSsboTextureRefsPerInstance > 4u,
	"every measured master uses exactly 4 textures, so the old 4-slot quota had ZERO headroom");

/// @brief Region 0 opens the buffer.
static_assert(Maho::KMaterialSsboHeaderOffsetBytes == 0ull,
	"the header region opens the buffer (`uMaterial.Header[0]` is instance 0's first word)");
/// @brief `ParamData` starts exactly after the last 64-byte instance header.
static_assert(Maho::KMaterialSsboParamDataOffsetBytes
		== static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances) * Maho::KMaterialGpuHeaderBytes,
	"ParamData must start after `instances * 64` bytes of headers");
/// @brief `TextureRefs` starts exactly after the last `vec4` parameter row.
static_assert(Maho::KMaterialSsboTextureRefOffsetBytes
		== Maho::KMaterialSsboParamDataOffsetBytes
			+ static_cast<std::uint64_t>(Maho::KMaterialSsboMaxParamVec4) * 16ull,
	"the texture region starts exactly after the last vec4 row");
/// @brief `CustomData` is 16-byte aligned (a `std430` `vec4[]` array cannot start mid-element).
static_assert(Maho::KMaterialSsboCustomDataOffsetBytes % 16ull == 0ull,
	"the custom-data region must be 16-byte aligned");
/// @brief The emitted declaration packs the regions with NO padding, so the CPU may not insert any.
static_assert(Maho::KMaterialSsboCustomDataOffsetBytes
		== Maho::KMaterialSsboTextureRefOffsetBytes
			+ static_cast<std::uint64_t>(Maho::KMaterialSsboMaxTextureRefs) * 4ull,
	"the emitted std430 block has no padding between the texture region and CustomData");
/// @brief The slot ends exactly after the last instance's four `vec4` custom rows.
static_assert(Maho::KMaterialSsboBufferBytes
		== Maho::KMaterialSsboCustomDataOffsetBytes
			+ static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances)
				* Maho::KMaterialSsboCustomBytesPerInstance,
	"BufferBytes must be CustomDataOffset + instances * 64");
/// @brief One slot is exactly `instances * bytes-per-instance` (no hidden padding anywhere).
static_assert(Maho::KMaterialSsboBufferBytes
		== static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances) * Maho::KMaterialSsboBytesPerInstance,
	"a slot must be exactly instances * bytes-per-instance");
/// @brief The region sizes are the PRODUCT of the instance count and the per-instance stride.
static_assert(Maho::KMaterialSsboMaxParamVec4
		== Maho::KMaterialSsboMaxInstances * Maho::KMaterialSsboParamVec4PerInstance,
	"the parameter region is (instances x vec4-per-instance): raising one must raise the other");
static_assert(Maho::KMaterialSsboMaxTextureRefs
		== Maho::KMaterialSsboMaxInstances * Maho::KMaterialSsboTextureRefsPerInstance,
	"the texture region is (instances x refs-per-instance)");
/// @brief Vulkan guarantees `maxStorageBufferRange >= 128 MiB` on EVERY conformant device.
static_assert(Maho::KMaterialSsboBufferBytes <= 128ull * 1024ull * 1024ull,
	"one slot must fit Vulkan's guaranteed minimum maxStorageBufferRange (128 MiB)");
/// @brief The worst legal ring (`KMaxFramesInFlight == 16`) must still fit that guaranteed minimum.
static_assert(Maho::KMaterialSsboBufferBytes * 16ull <= 128ull * 1024ull * 1024ull,
	"a 16-deep ring (RHI's KMaxFramesInFlight) must still fit Vulkan's guaranteed minimum");

namespace
{

/// @brief Extracts `N` out of the first `<Name>[<N>u]` declaration inside `Text`.
///
/// Deliberately a real parser over the emitted TEXT rather than a second `std::to_string(...)` comparison:
/// the point of the case is that the string a shader compiler sees carries the CPU's numbers, so the test
/// reads what a shader compiler would read.
[[nodiscard]] bool TryParseArrayLength(std::string_view Text, std::string_view Name,
	std::uint64_t& OutLength)
{
	const std::string Needle = std::string(Name) + "[";
	const std::size_t Open   = Text.find(Needle);
	if (Open == std::string_view::npos)
	{
		return false;
	}
	std::size_t   Cursor = Open + Needle.size();
	std::uint64_t Value  = 0;
	bool          bDigit = false;
	while (Cursor < Text.size() && Text[Cursor] >= '0' && Text[Cursor] <= '9')
	{
		Value  = (Value * 10u) + static_cast<std::uint64_t>(Text[Cursor] - '0');
		bDigit = true;
		++Cursor;
	}
	if (!bDigit || Cursor >= Text.size() || Text[Cursor] != 'u')
	{
		return false;
	}
	if (Cursor + 1u >= Text.size() || Text[Cursor + 1u] != ']')
	{
		return false;
	}
	OutLength = Value;
	return true;
}

/// @brief `true` when `Text` contains `Needle` (a plain substring; the whole text is reported on failure).
[[nodiscard]] bool Contains(std::string_view Text, std::string_view Needle)
{
	return Text.find(Needle) != std::string_view::npos;
}

/// @brief `"<Label>=<Value>"`, the shape every `Context.Report` / failure detail here uses.
[[nodiscard]] std::string Describe(std::string_view Label, std::uint64_t Value)
{
	return std::string(Label) + "=" + std::to_string(Value);
}

/// @brief Runs every run-time assertion of `Material.SsboCapacityContract`.
void SsboCapacityContract(Maho::Test::FCaseContext& Context)
{
	const std::string Declaration = Maho::BuildMaterialParamSsboGlslDeclaration();
	Context.Report(Describe("instances", Maho::KMaterialSsboMaxInstances));
	Context.Report(Describe("vec4 per instance", Maho::KMaterialSsboParamVec4PerInstance));
	Context.Report(Describe("texture refs per instance", Maho::KMaterialSsboTextureRefsPerInstance));
	Context.Report(Describe("header offset bytes", Maho::KMaterialSsboHeaderOffsetBytes));
	Context.Report(Describe("param data offset bytes", Maho::KMaterialSsboParamDataOffsetBytes));
	Context.Report(Describe("texture ref offset bytes", Maho::KMaterialSsboTextureRefOffsetBytes));
	Context.Report(Describe("custom data offset bytes", Maho::KMaterialSsboCustomDataOffsetBytes));
	Context.Report(Describe("one slot bytes", Maho::KMaterialSsboBufferBytes));
	Context.Report(Describe("bytes per instance", Maho::KMaterialSsboBytesPerInstance));

	// ── 1) The emitted declaration carries the SAME numbers as the CPU region map ─────────────────
	MAHO_TEST_REQUIRE_MSG(Context, !Declaration.empty(), "the emitter must produce a declaration");
	MAHO_TEST_CHECK_MSG(Context,
		Contains(Declaration, "layout(std430, set = 0, binding = "
			+ std::to_string(Maho::KMaterialSsboBinding) + ") readonly buffer "
			+ std::string(Maho::KMaterialSsboBlockName)),
		"the declaration must bind the table at Set 0 binding "
			+ std::to_string(Maho::KMaterialSsboBinding) + ":\n" + Declaration);
	MAHO_TEST_CHECK_MSG(Context,
		Contains(Declaration, "} " + std::string(Maho::KMaterialSsboInstanceName) + ";"),
		"the block must end by declaring the `uMaterial` instance handle:\n" + Declaration);

	std::uint64_t HeaderWords = 0;
	std::uint64_t ParamRows   = 0;
	std::uint64_t TextureRefs = 0;
	std::uint64_t CustomRows  = 0;
	MAHO_TEST_REQUIRE_MSG(Context, TryParseArrayLength(Declaration, "Header", HeaderWords),
		"the declaration must declare `uint Header[Nu];`:\n" + Declaration);
	MAHO_TEST_REQUIRE_MSG(Context, TryParseArrayLength(Declaration, "ParamData", ParamRows),
		"the declaration must declare `vec4 ParamData[Nu];`:\n" + Declaration);
	MAHO_TEST_REQUIRE_MSG(Context, TryParseArrayLength(Declaration, "TextureRefs", TextureRefs),
		"the declaration must declare `uint TextureRefs[Nu];`:\n" + Declaration);
	MAHO_TEST_REQUIRE_MSG(Context, TryParseArrayLength(Declaration, "CustomData", CustomRows),
		"the declaration must declare `vec4 CustomData[Nu];`:\n" + Declaration);
	Context.Report(Describe("GLSL Header words", HeaderWords));
	Context.Report(Describe("GLSL ParamData rows", ParamRows));
	Context.Report(Describe("GLSL TextureRefs", TextureRefs));
	Context.Report(Describe("GLSL CustomData rows", CustomRows));

	MAHO_TEST_CHECK_MSG(Context,
		HeaderWords == static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances)
			* Maho::KMaterialSsboHeaderWordsPerInstance,
		Describe("GLSL `uint Header[]` must be instances * header words, expected",
			static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances)
				* Maho::KMaterialSsboHeaderWordsPerInstance));
	MAHO_TEST_CHECK_MSG(Context, ParamRows == Maho::KMaterialSsboMaxParamVec4,
		Describe("GLSL `vec4 ParamData[]` must be MaxParamVec4, expected",
			Maho::KMaterialSsboMaxParamVec4));
	MAHO_TEST_CHECK_MSG(Context, TextureRefs == Maho::KMaterialSsboMaxTextureRefs,
		Describe("GLSL `uint TextureRefs[]` must be MaxTextureRefs, expected",
			Maho::KMaterialSsboMaxTextureRefs));
	MAHO_TEST_CHECK_MSG(Context,
		CustomRows == static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances)
			* Maho::KMaterialSsboCustomVec4PerInstance,
		Describe("GLSL `vec4 CustomData[]` must be instances * 4, expected",
			static_cast<std::uint64_t>(Maho::KMaterialSsboMaxInstances)
				* Maho::KMaterialSsboCustomVec4PerInstance));

	// The textual lengths must imply EXACTLY the CPU byte map (`std430`: `uint` = 4 B, `vec4` = 16 B).
	// This is the assertion that catches the whole "capacity raised, offset left behind" class of bug.
	MAHO_TEST_CHECK_MSG(Context, HeaderWords * 4ull == Maho::KMaterialSsboParamDataOffsetBytes,
		Describe("the declared Header extent must equal ParamDataOffset (HeaderWords * 4), got",
			HeaderWords * 4ull));
	MAHO_TEST_CHECK_MSG(Context,
		ParamRows * 16ull
			== Maho::KMaterialSsboTextureRefOffsetBytes - Maho::KMaterialSsboParamDataOffsetBytes,
		Describe("the declared ParamData extent must equal the texture region size (rows * 16), got",
			ParamRows * 16ull));
	MAHO_TEST_CHECK_MSG(Context,
		TextureRefs * 4ull
			== Maho::KMaterialSsboCustomDataOffsetBytes - Maho::KMaterialSsboTextureRefOffsetBytes,
		Describe("the declared TextureRefs extent must fill the gap to CustomData (refs * 4), got",
			TextureRefs * 4ull));
	MAHO_TEST_CHECK_MSG(Context,
		CustomRows * 16ull == Maho::KMaterialSsboBufferBytes - Maho::KMaterialSsboCustomDataOffsetBytes,
		Describe("the declared CustomData extent must end the slot (rows * 16), got", CustomRows * 16ull));

	// ── 2) Over-limit rejection: exactly N slots, then `-1` ───────────────────────────────────────
	{
		Maho::FMaterialSsboSlotPool Pool;
		MAHO_TEST_CHECK_MSG(Context, Pool.GetCapacity() == Maho::KMaterialSsboMaxInstances,
			Describe("a default pool bounds itself to the ABI maximum, got", Pool.GetCapacity()));

		std::int32_t Index64 = -1;
		for (std::uint32_t Step = 0; Step <= 64u; ++Step)
		{
			Index64 = Pool.Allocate();
		}
		MAHO_TEST_CHECK_MSG(Context, Index64 == 64,
			Describe("instance index 64 must now be a normal, GRANTED slot (the old ceiling), got",
				static_cast<std::uint64_t>(Index64)));

		std::int32_t Last = Index64;
		for (std::uint32_t Step = 65u; Step < Maho::KMaterialSsboMaxInstances; ++Step)
		{
			Last = Pool.Allocate();
			if (Last < 0)
			{
				break;
			}
		}
		MAHO_TEST_CHECK_MSG(Context, Last == static_cast<std::int32_t>(Maho::KMaterialSsboMaxInstances - 1u),
			Describe("the last ALLOCATABLE slot must be instances - 1, got", static_cast<std::uint64_t>(Last)));
		MAHO_TEST_CHECK_MSG(Context, Pool.GetLiveCount() == Maho::KMaterialSsboMaxInstances,
			Describe("every slot must be live before the refusal, got", Pool.GetLiveCount()));
		MAHO_TEST_CHECK_MSG(Context, Pool.IsFull(), "the pool must report itself full at the ABI maximum");
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == -1,
			"the instance AFTER the ABI maximum must be the first one refused");

		// A released slot is handed back before the pool claims to be full: that is what keeps a long-lived
		// scene's live slots dense (and a dense table is what keeps a frame's dirty-range upload small).
		const std::uint32_t Victim = 7u;
		Pool.Release(Victim);
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == static_cast<std::int32_t>(Victim),
			"a released slot must be reused before the pool reports itself full again");
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == -1,
			"the pool must be full again once the recycled slot is taken");
		// A stale / out-of-range release must be ignored, never re-open the pool.
		Pool.Release(Maho::KMaterialSsboMaxInstances + 5u);
		MAHO_TEST_CHECK_MSG(Context, Pool.GetLiveCount() == Maho::KMaterialSsboMaxInstances,
			Describe("an out-of-range release must not change the live count, got", Pool.GetLiveCount()));
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == -1,
			"an out-of-range release must not hand out a slot");
		Pool.Clear();
		MAHO_TEST_CHECK_MSG(Context, Pool.GetLiveCount() == 0u,
			Describe("`Clear` must forget every live slot, got", Pool.GetLiveCount()));
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == 0,
			"`Clear` must restart the bump cursor at slot 0");
	}
	{
		// The floor the plan names explicitly: 1025 instances must all be addressable.
		Maho::FMaterialSsboSlotPool Pool(1025u);
		MAHO_TEST_REQUIRE_MSG(Context, Pool.GetCapacity() == 1025u,
			Describe("a 1025-slot pool must keep its own capacity, got", Pool.GetCapacity()));
		for (std::uint32_t Index = 0; Index < 1025u; ++Index)
		{
			MAHO_TEST_REQUIRE_MSG(Context, Pool.Allocate() == static_cast<std::int32_t>(Index),
				Describe("a 1025-slot pool must hand out slot", Index));
		}
		MAHO_TEST_CHECK_MSG(Context, Pool.Allocate() == -1,
			"a 1025-slot pool must refuse the 1026th instance");
	}
	{
		// A config that asks for LESS keeps the "smaller only" semantics, and asking for MORE is clamped to
		// the ABI rather than silently producing a pool the shader cannot address.
		Maho::FMaterialSsboSlotPool Small(16u);
		MAHO_TEST_CHECK_MSG(Context, Small.GetCapacity() == 16u,
			Describe("a smaller config must be taken as given, got", Small.GetCapacity()));
		Maho::FMaterialSsboSlotPool Over(Maho::KMaterialSsboMaxInstances + 4096u);
		MAHO_TEST_CHECK_MSG(Context, Over.GetCapacity() == Maho::KMaterialSsboMaxInstances,
			Describe("a request above the ABI must clamp to it, got", Over.GetCapacity()));
		Maho::FMaterialSsboSlotPool Zero(0u);
		MAHO_TEST_CHECK_MSG(Context, Zero.GetCapacity() == 1u,
			Describe("a capacity of 0 means 'one slot', never 'unbounded', got", Zero.GetCapacity()));
	}
}

} // namespace

MAHO_TEST_CASE("Material.SsboCapacityContract", SsboCapacityContract)
