/// @file
/// @brief 匿名 `WorldPartition.dll`：把纯机制服务 `IWorldPartitionService` 注册进进程级服务表。
///
/// 依赖红线（`dumpbin /DEPENDENTS WorldPartition.dll` 见真章）：
///   - `Dependencies = {}`：本插件**没有**运行时依赖。它不需要 `Log`、`Platform`、`RHI`、`Render`、
///     `ECS`、`Asset`、`Reflect`、`Archive` 中的任何一个；一个 Vulkan-less 的 CLI 进程里它照样完整
///     工作。
///   - 构建期只命名 header-only 的 `Math` 与 `Log.Interfaces`（include path，零 `.lib`），因此
///     PE 导入表严格是 `MahoCore.dll + KERNEL32.dll + MSVC CRT`。
///   - 不创建线程、不读写文件、不接触 GPU：三条红线（第 3 层职责）在实现里是可审计的。
///   - 只注册**一个**服务。租约 / 写锁 / Revision-CAS 已随编辑总线一起分解掉，本插件不再对外提供
///     任何"谁可以改什么"的仲裁入口。
#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <WorldPartition/IWorldPartition.h>

#include "WorldPartitionService.h"

#include <cstddef>
#include <memory>

namespace
{

/// @brief 模块持有的服务实例。它只活在这个 DLL 里，对外只有接口指针。
struct FWorldPartitionState
{
	Maho::WorldPartitionDetail::CWorldPartitionService PartitionService;
};

/// @brief 匿名模块：注册 / 注销分区服务。
class FWorldPartitionModule final : public Maho::IModule
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		State = std::make_unique<FWorldPartitionState>();

		if (!Context.Services.Register<Maho::IWorldPartitionService>(
				static_cast<Maho::IWorldPartitionService*>(&State->PartitionService)))
		{
			Maho::ReportError("WorldPartition: failed to register IWorldPartitionService");
			State.reset();
			return false;
		}

		// 纯字面量参数：Shipping 把日志体剥空时不会留下"未使用变量"。
		MAHO_LOG_INFO("WorldPartition", "world-partition mechanisms ready (no runtime dependency)");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		if (!State)
		{
			return;
		}
		(void)Context.Services.Unregister<Maho::IWorldPartitionService>(
			static_cast<Maho::IWorldPartitionService*>(&State->PartitionService));
		State.reset();
	}

private:
	std::unique_ptr<FWorldPartitionState> State;
};

} // namespace

// 零运行时依赖：本插件在任何批次的第一个被安装，也可以在空进程里单独安装。
static constexpr const char* KWorldPartitionDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FWorldPartitionModule, "WorldPartition", KWorldPartitionDependencies)
