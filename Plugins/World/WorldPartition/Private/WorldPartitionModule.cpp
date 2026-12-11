/// @file
/// @brief 匿名 `WorldPartition.dll`：把两个纯机制服务（`IWorldPartitionService` /
///        `ISpatialLeaseService`）注册进进程级服务表。
///
/// 依赖红线（`dumpbin /DEPENDENTS WorldPartition.dll` 见真章）：
///   - `Dependencies = {}`：本插件**没有**运行时依赖。它不需要 `Log`、`Platform`、`RHI`、`Render`、
///     `ECS`、`Asset`、`Reflect`、`Archive` 中的任何一个；一个 Vulkan-less 的 CLI 进程里它照样完整
///     工作。
///   - 构建期只命名 header-only 的 `Math` 与 `Log.Interfaces`（include path，零 `.lib`），因此
///     PE 导入表严格是 `MahoCore.dll + KERNEL32.dll + MSVC CRT`。
///   - 不创建线程、不读写文件、不接触 GPU：三个红线（第 3 层职责）在实现里是可审计的。
#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/ISpatialLease.h>

#include "WorldPartitionService.h"

#include <cstddef>
#include <memory>

namespace
{

/// @brief 模块持有的两个服务实例。它们只活在这个 DLL 里，对外只有接口指针。
struct FWorldPartitionState
{
	Maho::WorldPartitionDetail::CWorldPartitionService PartitionService;
	Maho::WorldPartitionDetail::CSpatialLeaseService  LeaseService;
};

/// @brief 匿名模块：注册 / 注销两个服务。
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
		if (!Context.Services.Register<Maho::ISpatialLeaseService>(
				static_cast<Maho::ISpatialLeaseService*>(&State->LeaseService)))
		{
			Maho::ReportError("WorldPartition: failed to register ISpatialLeaseService");
			(void)Context.Services.Unregister<Maho::IWorldPartitionService>(
				static_cast<Maho::IWorldPartitionService*>(&State->PartitionService));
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
		// 逆序注销：租约服务先走（它可能被上层诊断面板引用），再走分区服务。
		(void)Context.Services.Unregister<Maho::ISpatialLeaseService>(
			static_cast<Maho::ISpatialLeaseService*>(&State->LeaseService));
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
