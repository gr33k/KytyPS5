#include "graphics/host_gpu/renderer/commandScheduler.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <optional>

namespace Libs::Graphics {

static thread_local CommandScheduler* g_deferred_callback_scheduler = nullptr;
static std::atomic<uint64_t>          g_ops_since_submit {0};

CommandScheduler::CommandPool::CommandPool(GraphicContext& graphics, MasterSemaphore& master)
    : m_graphics(graphics), m_master(master) {
	EXIT_IF(graphics.queue_family == static_cast<uint32_t>(-1));
	vk::CommandPoolCreateInfo create {};
	create.queueFamilyIndex = graphics.queue_family;
	create.flags            = vk::CommandPoolCreateFlagBits::eTransient |
	                          vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	const auto result       = graphics.device.createCommandPool(&create, nullptr, &m_pool);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_pool == nullptr);
}

CommandScheduler::CommandPool::~CommandPool() {
	m_graphics.device.destroyCommandPool(m_pool, nullptr);
}

size_t CommandScheduler::CommandPool::Grow() {
	const auto first = m_ticks.size();
	m_ticks.resize(first + GrowStep);
	m_buffers.resize(first + GrowStep);

	vk::CommandBufferAllocateInfo allocate {};
	allocate.commandPool        = m_pool;
	allocate.level              = vk::CommandBufferLevel::ePrimary;
	allocate.commandBufferCount = static_cast<uint32_t>(GrowStep);
	EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, m_buffers.data() + first) !=
	        vk::Result::eSuccess);
	return first;
}

vk::CommandBuffer CommandScheduler::CommandPool::Commit() {
	auto       gpu_tick = m_master.KnownGpuTick();
	const auto search   = [this, &gpu_tick](size_t begin, size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) {
				// The submit tick is assigned later, in Submit; until then the
				// buffer must not be considered reusable.
				m_ticks[index] = std::numeric_limits<uint64_t>::max();
				return index;
			}
		}
		return std::nullopt;
	};

	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) {
		found = search(0, m_hint);
	}
	if (!found) {
		found           = Grow();
		m_ticks[*found] = std::numeric_limits<uint64_t>::max();
	}

	m_hint = (*found + 1) % m_ticks.size();
	return m_buffers[*found];
}

void CommandScheduler::CommandPool::AssignTick(vk::CommandBuffer buffer, uint64_t tick) {
	for (size_t index = 0; index < m_buffers.size(); ++index) {
		if (m_buffers[index] == buffer) {
			m_ticks[index] = tick;
			return;
		}
	}
	EXIT("CommandPool::AssignTick: unknown command buffer\n");
}

bool CommandScheduler::InDeferredOperation() noexcept {
	return g_deferred_callback_scheduler != nullptr;
}

CommandScheduler::CommandScheduler(RenderContext& context, GraphicContext& graphics)
    : m_master(graphics), m_context(context), m_graphics(graphics),
      m_command_pool(graphics, m_master), m_command(*this),
      m_priority_thread([this](std::stop_token stop) { PriorityOperationsThread(stop); }) {}

CommandScheduler::~CommandScheduler() {
	Shutdown();
}

void CommandScheduler::Shutdown() {
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Closed) {
			return;
		}
		if (g_deferred_callback_scheduler == this) {
			EXIT_IF(m_operation_state == OperationState::Open);
			// A priority callback cannot join its own runner, while a normal callback can be
			// executing inside the shutdown owner's final PopPendingOperations. The owning
			// thread will finish shutdown after this callback returns.
			return;
		}
		if (m_operation_state == OperationState::Draining) {
			m_operation_available.wait(
			    lock, [this] { return m_operation_state == OperationState::Closed; });
			return;
		}
		m_operation_state = OperationState::Draining;
	}
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	PopPendingOperations();
	DrainPriorityOperations();
	m_priority_thread.request_stop();
	m_operation_available.notify_all();
	if (m_priority_thread.joinable()) {
		m_priority_thread.join();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(!m_pending_operations.empty() || !m_priority_operations.empty() ||
		        m_priority_active_tick != 0);
		m_operation_state = OperationState::Closed;
	}
	m_operation_available.notify_all();
}

void CommandScheduler::Begin(HW::Context& registers, HW::UserConfig& user_config,
                             HW::Shader& shaders) {
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(m_operation_state != OperationState::Open);
	}
	m_command.Bind(registers, user_config, shaders);

	if (m_command.IsInvalid()) {
		BeginNext();
	}
}

void CommandScheduler::Flush() {
	SubmitInfo submit;
	Flush(submit);
}

void CommandScheduler::Flush(SubmitInfo& submit) {
	Submit(submit);
	BeginNext();
}

void CommandScheduler::FlushIfBatchLong() {
	static const uint64_t threshold = [] {
		const char* env = std::getenv("KYTY_FLUSH_EVERY_OPS");
		return env != nullptr ? std::strtoull(env, nullptr, 10) : uint64_t {0};
	}();
	if (threshold == 0 || !Active() || m_command.IsInvalid() || IsRendering()) {
		return;
	}
	if (g_ops_since_submit.load(std::memory_order_relaxed) < threshold) {
		return;
	}
	Flush();
}

void CommandScheduler::Finish() {
	CheckActive();
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	BeginNext();
	PopPendingOperations();
}

void CommandScheduler::Wait(uint64_t tick) {
	EXIT_IF(tick > CurrentTick());
	if (tick == CurrentTick()) {
		CheckActive();
		// A stream-buffer wrap can wait while a draw is being prepared through a reference to
		// Current(). The wrapper stays stable while its pooled Vulkan buffer is retired. Deferred
		// resources are released only at the next GPU operation boundary.
		const auto submitted_tick = Submit();
		EXIT_IF(submitted_tick != tick);
		m_master.Wait(tick);
		BeginNext();
	} else {
		m_master.Wait(tick);
	}
}

void CommandScheduler::PopPendingOperations() {
	for (;;) {
		PendingOperation operation;
		{
			std::lock_guard lock(m_operation_mutex);
			if (m_pending_operations.empty() || !IsFree(m_pending_operations.front().tick)) {
				return;
			}
			operation = std::move(m_pending_operations.front());
			m_pending_operations.pop();
		}
		WaitPriorityOperations(operation.tick);
		RunOperation(std::move(operation.callback));
	}
}

void CommandScheduler::DeferOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), false);
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), true);
}

void CommandScheduler::QueueOperation(Common::UniqueFunction<void>&& operation, bool priority) {
	CheckActive();
	EXIT_IF(!operation);
	std::unique_lock lock(m_operation_mutex);
	if (m_operation_state == OperationState::Open) {
		auto& queue = priority ? m_priority_operations : m_pending_operations;
		queue.push({std::move(operation), CurrentTick()});
		lock.unlock();
		if (priority) {
			m_operation_available.notify_one();
		}
		return;
	}
	if (g_deferred_callback_scheduler != this) {
		m_operation_available.wait(lock,
		                           [this] { return m_operation_state == OperationState::Closed; });
	}
	lock.unlock();
	operation();
}

bool CommandScheduler::HasPendingPriorityOperations() {
	std::lock_guard lock(m_operation_mutex);
	return !m_priority_operations.empty() || m_priority_active_tick != 0;
}

void CommandScheduler::PriorityOperationsThread(std::stop_token stop) {
	while (!stop.stop_requested()) {
		PendingOperation operation;
		{
			std::unique_lock lock(m_operation_mutex);
			m_operation_available.wait(lock, [this, &stop] {
				return stop.stop_requested() || !m_priority_operations.empty();
			});
			if (stop.stop_requested()) {
				return;
			}
			operation = std::move(m_priority_operations.front());
			m_priority_operations.pop();
			m_priority_active_tick = operation.tick;
		}
		m_master.Wait(operation.tick);
		if (!stop.stop_requested()) {
			RunOperation(std::move(operation.callback));
		}
		{
			std::lock_guard lock(m_operation_mutex);
			m_priority_active_tick = 0;
		}
		m_operation_available.notify_all();
	}
}

void CommandScheduler::DrainPriorityOperations() {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(
	    lock, [this] { return m_priority_operations.empty() && m_priority_active_tick == 0; });
}

void CommandScheduler::WaitPriorityOperations(uint64_t tick) {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(lock, [this, tick] {
		const bool active_before_or_at =
		    m_priority_active_tick != 0 && m_priority_active_tick <= tick;
		const bool queued_before_or_at =
		    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
		return !active_before_or_at && !queued_before_or_at;
	});
}

void CommandScheduler::RunOperation(Common::UniqueFunction<void>&& operation) {
	auto* previous                = g_deferred_callback_scheduler;
	g_deferred_callback_scheduler = this;
	operation();
	g_deferred_callback_scheduler = previous;
}

bool CommandScheduler::IsFree(uint64_t tick) {
	if (m_master.IsFree(tick)) {
		return true;
	}
	m_master.Refresh();
	return m_master.IsFree(tick);
}

void CommandScheduler::CheckActive() const {
	EXIT_IF(!Active());
}
CommandBuffer& CommandScheduler::Current() {
	EXIT_IF(m_command.IsInvalid());
	return m_command;
}

CommandBuffer& CommandScheduler::BeginCommand() {
	EXIT_IF(!m_command.IsInvalid());
	m_command.m_buffer = m_command_pool.Commit();
	m_command.Begin();
	m_dynamic_state.Invalidate();
	return m_command;
}

uint64_t CommandScheduler::Submit(SubmitInfo submit) {
	EXIT_IF(m_command.IsInvalid());

	m_command.End();
	const auto buffer   = m_command.m_buffer;
	auto&      graphics = m_graphics;
	EXIT_IF(graphics.queue == nullptr);

	vk::Result result;
	uint64_t   tick;
	{
		Common::LockGuard lock(graphics.queue_mutex);
		tick = m_master.NextTick();
		m_command_pool.AssignTick(buffer, tick);
		{
			char marker[64] = {};
			std::snprintf(marker, sizeof(marker), "--- submit tick=%llu ---",
			              static_cast<unsigned long long>(tick));
			RecordGpuWork(marker);
			g_ops_since_submit.store(0, std::memory_order_relaxed);
		}
		submit.AddSignal(m_master.Handle(), tick);

		vk::TimelineSemaphoreSubmitInfo timeline_info {};
		timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
		timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
		timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
		timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();

		vk::SubmitInfo submit_info {};
		submit_info.pNext                = &timeline_info;
		submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
		submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
		submit_info.pWaitDstStageMask    = submit.wait_stages.data();
		submit_info.commandBufferCount   = 1;
		submit_info.pCommandBuffers      = &buffer;
		submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
		submit_info.pSignalSemaphores    = submit.signal_semaphores.data();

		result = graphics.queue.submit(1, &submit_info, nullptr);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);

	if ((tick % 5000) == 0 && m_graphics.allocator != nullptr) {
		VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
		vmaGetHeapBudgets(m_graphics.allocator, budgets);
		std::printf("VRAM at tick %llu: heap0 usage=%llu budget=%llu buffers=%llu textures=%llu\n",
		            static_cast<unsigned long long>(tick),
		            static_cast<unsigned long long>(budgets[0].usage),
		            static_cast<unsigned long long>(budgets[0].budget),
		            static_cast<unsigned long long>(m_context.GetBufferCache().UsedMemory()),
		            static_cast<unsigned long long>(m_context.GetTextureCache().UsedMemory()));
		std::fflush(stdout);
	}

	if (result != vk::Result::eSuccess) {
		// Submits run in order, so the device may have been lost in an
		// earlier packet: the timeline counter is the last completed tick.
		m_master.Refresh();
		const auto last_completed = m_master.KnownGpuTick();
		const auto hung_tick      = last_completed == UINT64_MAX || last_completed + 1 >= tick
		                                ? (tick >= 4 ? tick - 4 : 0)
		                                : last_completed + 1;
		std::printf("device lost: last completed tick=%llu, first incomplete tick=%llu "
		            "buffers=%llu textures=%llu\n",
		            static_cast<unsigned long long>(last_completed),
		            static_cast<unsigned long long>(hung_tick),
		            static_cast<unsigned long long>(m_context.GetBufferCache().UsedMemory()),
		            static_cast<unsigned long long>(m_context.GetTextureCache().UsedMemory()));
		MEMORYSTATUSEX memory_status {};
		memory_status.dwLength = sizeof(memory_status);
		if (GlobalMemoryStatusEx(&memory_status)) {
			std::printf("  system memory: load=%lu%% availPhys=%lluMB totalPhys=%lluMB "
			            "commit=%lluMB limit=%lluMB\n",
			            memory_status.dwMemoryLoad,
			            static_cast<unsigned long long>(memory_status.ullAvailPhys >> 20),
			            static_cast<unsigned long long>(memory_status.ullTotalPhys >> 20),
			            static_cast<unsigned long long>(
			                (memory_status.ullTotalPageFile - memory_status.ullAvailPageFile) >> 20),
			            static_cast<unsigned long long>(memory_status.ullTotalPageFile >> 20));
		}
		if (m_graphics.allocator != nullptr) {
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
			vmaGetHeapBudgets(m_graphics.allocator, budgets);
			for (uint32_t heap = 0; heap < VK_MAX_MEMORY_HEAPS; ++heap) {
				if (budgets[heap].budget == 0) {
					continue;
				}
				std::printf("  VRAM heap %u: usage=%llu budget=%llu\n", heap,
				            static_cast<unsigned long long>(budgets[heap].usage),
				            static_cast<unsigned long long>(budgets[heap].budget));
			}
			VmaTotalStatistics stats {};
			vmaCalculateStatistics(m_graphics.allocator, &stats);
			const VkPhysicalDeviceMemoryProperties* props = nullptr;
			vmaGetMemoryProperties(m_graphics.allocator, &props);
			if (props != nullptr) {
				for (uint32_t type = 0; type < props->memoryTypeCount; ++type) {
					const auto& mt = stats.memoryType[type];
					if (mt.statistics.allocationBytes == 0 && mt.statistics.blockBytes == 0) {
						continue;
					}
					std::printf("  VMA type %u heap %u: allocations=%u allocBytes=%llu "
					            "blocks=%u blockBytes=%llu\n",
					            type, props->memoryTypes[type].heapIndex,
					            mt.statistics.allocationCount,
					            static_cast<unsigned long long>(mt.statistics.allocationBytes),
					            mt.statistics.blockCount,
					            static_cast<unsigned long long>(mt.statistics.blockBytes));
				}
			}
		}
		std::fflush(stdout);
		DumpRecordedGpuWork(hung_tick);
		EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), tick);
	}

	m_command.m_buffer = nullptr;
	return tick;
}

void CommandScheduler::BeginNext() {
	CheckActive();
	BeginCommand();
}

// ---------------------------------------------------------------------------
// Recent GPU work, printed when a submit fails so a hang can be attributed to
// the shader that was running.
// ---------------------------------------------------------------------------
namespace {
constexpr size_t kRecordedWorkLimit = 65536;
std::mutex       g_work_mutex;
std::deque<std::string> g_recent_work;
} // namespace

void RecordGpuWork(const std::string& label) {
	g_ops_since_submit.fetch_add(1, std::memory_order_relaxed);
	std::lock_guard lock(g_work_mutex);
	g_recent_work.push_back(label);
	if (g_recent_work.size() > kRecordedWorkLimit) {
		g_recent_work.pop_front();
	}
}

void DumpRecordedGpuWork(uint64_t hung_tick) {
	std::lock_guard lock(g_work_mutex);
	std::printf("GPU work of first incomplete tick=%llu:\n",
	            static_cast<unsigned long long>(hung_tick));
	// Labels for a tick's command buffer are recorded while it is built, i.e.
	// before its "--- submit tick=N ---" marker, so tick N's ops sit between
	// the markers of N-1 and N.
	const auto marker = [](uint64_t tick) {
		char text[64] = {};
		std::snprintf(text, sizeof(text), "--- submit tick=%llu ---",
		              static_cast<unsigned long long>(tick));
		return std::string(text);
	};
	const auto before = hung_tick > 1 ? marker(hung_tick - 1) : std::string();
	const auto at     = marker(hung_tick);
	size_t     begin  = 0;
	size_t     end    = g_recent_work.size();
	for (size_t i = 0; i < g_recent_work.size(); i++) {
		if (!before.empty() && g_recent_work[i] == before) {
			begin = i + 1;
			break;
		}
	}
	for (size_t i = begin; i < g_recent_work.size(); i++) {
		if (g_recent_work[i] == at) {
			end = i + 1;
			break;
		}
	}
	if (begin >= end) {
		begin = g_recent_work.size() > 8192 ? g_recent_work.size() - 8192 : 0;
		end   = g_recent_work.size();
	}
	for (size_t i = begin; i < end; i++) {
		std::printf("  %s\n", g_recent_work[i].c_str());
	}
	std::fflush(stdout);
	g_recent_work.clear();
}

} // namespace Libs::Graphics
