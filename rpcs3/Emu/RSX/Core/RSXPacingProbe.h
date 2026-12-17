#pragma once

#include "util/types.hpp"

#include <atomic>
#include <chrono>

// rpcs3-fabled: "Log frame pacing". Host time the renderer spent blocked on the GPU (fence waits and
// direct queue submits) since the display engine last took the count. Without this, a frame the GPU
// or the swapchain held back (with VSync, the display) is filed as emulator "work" in the frame split.
namespace rsx::pacing
{
	inline std::atomic<u64> g_gpu_wait_us{0};

	inline u64 steady_us()
	{
		return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	struct gpu_wait_scope
	{
		const u64 start = steady_us();

		~gpu_wait_scope()
		{
			g_gpu_wait_us.fetch_add(steady_us() - start, std::memory_order_relaxed);
		}
	};
}
