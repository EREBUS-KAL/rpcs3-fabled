#include "stdafx.h"
#include "RSXDisplayEngine.h"
#include "RSXDisplayOutput.h"
#include "RSXPowerMgmt.h"

#include "Emu/RSX/RSXThread.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Emu/Cell/lv2/sys_time.h"
#include "Emu/System.h"
#include "Emu/system_config.h"

#include "RSXPacingProbe.h"
#include "util/asm.hpp"
#include "util/serialization.hpp"

#ifdef _WIN32
#include <Windows.h>
#include <dwmapi.h>
#endif

extern atomic_t<u32> g_lv2_preempts_taken;

LOG_CHANNEL(perf_log, "PERF");

namespace rsx
{
	void display_engine::init(thread* pump, display_output* output)
	{
		m_pump = pump;
		m_output = output;
	}

	void display_engine::save(utils::serial& ar)
	{
		ar(vblank_count);

		b8 flip_pending{};

		if (ar.is_writing())
		{
			flip_pending = m_async_flip_request.requested.test(flip_request::emu_requested);
		}

		ar(flip_pending);

		if (flip_pending)
		{
			ar(vblank_at_flip);
			ar(m_async_flip_request.buffer, m_async_flip_request.context_id);

			if (!ar.is_writing())
			{
				m_async_flip_request.requested |= flip_request::emu_requested;
				flip_notification_count = 1;
			}
		}
	}

	void display_engine::on_thread_start()
	{
		last_guest_flip_timestamp = get_system_time() - 1000000;

		vblank_count = 0;
	}

	bool display_engine::request_emu_flip(u32 ctx_id, u32 buffer)
	{
		if (m_pump->is_current_thread()) // requested through command buffer
		{
			// The command buffer belongs to the bound context
			ensure(m_pump->get_context()->id() == ctx_id);

			// NOTE: The flip will clear any queued flip requests
			handle_emu_flip(buffer);
		}
		else // requested 'manually' through ppu syscall
		{
			if (m_async_flip_request.requested.test(flip_request::emu_requested))
			{
				// ignore multiple requests until previous happens
				return true;
			}

			m_async_flip_request.buffer = buffer;
			m_async_flip_request.context_id = ctx_id;
			m_async_flip_request.requested |= flip_request::emu_requested;

			m_pump->eng_interrupt_mask |= rsx::display_interrupt;

			if (m_pump->state & cpu_flag::exit)
			{
				// Resubmit possibly-ignored flip on savestate load
				return false;
			}
		}

		return true;
	}

	void display_engine::handle_pending_flip()
	{
		if (!m_async_flip_request.requested.test(flip_request::emu_requested))
		{
			return;
		}

		if (m_async_flip_request.context_id != m_pump->get_context()->id())
		{
			// The display buffers belong to another context. The RSX thread binds it between commands.
			return;
		}

		handle_emu_flip(m_async_flip_request.buffer);
	}

	void display_engine::handle_emu_flip(u32 buffer)
	{
		if (m_queued_flip.in_progress)
		{
			// Rescursion not allowed!
			return;
		}

		if (!m_queued_flip.pop(buffer))
		{
			// Frame was not queued before flipping
			m_pump->on_frame_end(m_pump->get_context(), buffer, true);
			ensure(m_queued_flip.pop(buffer));
		}

		double limit = 0.;
		const auto frame_limit = g_disable_frame_limit ? frame_limit_type::none : g_cfg.video.frame_limit;

		switch (frame_limit)
		{
		case frame_limit_type::none: limit = g_cfg.core.max_cpu_preempt_count_per_frame ? static_cast<double>(g_cfg.video.vblank_rate) : 0.; break;
		case frame_limit_type::_30: limit = 30.; break;
		case frame_limit_type::_50: limit = 50.; break;
		case frame_limit_type::_60: limit = 60.; break;
		case frame_limit_type::_120: limit = 120.; break;
		case frame_limit_type::display_rate: limit = cached_refresh_rate(); break;
		case frame_limit_type::_auto: limit = static_cast<double>(g_cfg.video.vblank_rate); break;
		case frame_limit_type::_ps3: limit = 0.; break;
		case frame_limit_type::infinite: limit = 0.; break;
		default:
			break;
		}

		if (double limit2 = g_cfg.video.second_frame_limit; limit2 >= 0.1 && (limit2 < limit || !limit))
		{
			// Apply a second limit
			limit = limit2;
		}

		m_pacing_limiter_us = 0;

		if (limit)
		{
			const u64 needed_us = static_cast<u64>(1000000 / limit);
			const u64 time = std::max<u64>(get_system_time(), target_rsx_flip_time > needed_us ? target_rsx_flip_time - needed_us : 0);

			if (int_flip_index)
			{
				if (target_rsx_flip_time > time + 1000)
				{
					const auto delay_us = target_rsx_flip_time - time;
					const u64 sleep_start = get_system_time();
					lv2_obj::wait_timeout(delay_us, nullptr, false);
					m_pump->performance_counters.idle_time += delay_us;
					// rpcs3-fabled: the sleep as it happened, oversleep included (Log frame pacing)
					m_pacing_limiter_us = static_cast<u32>(get_system_time() - sleep_start);
				}
			}

			target_rsx_flip_time = std::max(time, target_rsx_flip_time) + needed_us;
			flip_notification_count = 1;
		}
		else if (frame_limit == frame_limit_type::_ps3)
		{
			bool exit = false;

			if (vblank_at_flip == umax)
			{
				vblank_at_flip = +vblank_count;
				flip_notification_count = 1;
				exit = true;
			}

			if (m_pump->requested_vsync && (exit || vblank_at_flip == vblank_count))
			{
				// Not yet signaled, handle it later
				m_async_flip_request.buffer = buffer;
				m_async_flip_request.context_id = m_pump->get_context()->id();
				m_async_flip_request.requested |= flip_request::emu_requested;
				return;
			}

			vblank_at_flip = umax;
		}
		else
		{
			flip_notification_count = 1;
		}

		int_flip_index += flip_notification_count;

		m_pump->get_context()->current_display_buffer = buffer;
		m_queued_flip.emu_flip = true;
		m_queued_flip.in_progress = true;
		m_queued_flip.skip_frame |= g_cfg.video.disable_video_output && !g_cfg.video.perf_overlay.enabled;

		flip(m_queued_flip);

		last_emu_flip_host_us = get_system_time();
		last_guest_flip_timestamp = get_system_time() - 1000000;
		flip_status = CELL_GCM_DISPLAY_FLIP_STATUS_DONE;
		m_queued_flip.in_progress = false;

		while (flip_notification_count--)
		{
			if (!m_pump->isHLE)
			{
				// The context that flipped gets the notification
				context* ctx = m_pump->get_context();
				sys_rsx_context_attribute(ctx->id(), 0xFEC, buffer, 0, 0, 0);

				if (ctx->fw.unsent_gcm_events)
				{
					// TODO: A proper fix
					return;
				}

				continue;
			}

			if (auto ptr = m_pump->flip_handler)
			{
				m_pump->intr_thread->cmd_list
				({
					{ ppu_cmd::set_args, 1 }, u64{ 1 },
					{ ppu_cmd::lle_call, ptr },
					{ ppu_cmd::sleep, 0 }
				});

				m_pump->intr_thread->cmd_notify.store(1);
				m_pump->intr_thread->cmd_notify.notify_one();
			}
		}
	}

	void display_engine::queue_frame(const context* ctx, u32 buffer)
	{
		m_queued_flip.stats = ctx->stats;
		m_queued_flip.push(buffer);
		m_queued_flip.skip_frame = ctx->frame_skip.skip_current_frame;
	}

	void display_engine::flip(const display_flip_info_t& info)
	{
		auto renderer = m_pump->renderer();
		// GPU waits since the last present belong to this frame's work; those inside present_frame are present
		const u32 gpu_wait_us = static_cast<u32>(rsx::pacing::g_gpu_wait_us.exchange(0));
		const u32 event_wait_us = static_cast<u32>(rsx::pacing::g_event_wait_us.exchange(0));
		const u32 guest_wait_us = static_cast<u32>(rsx::pacing::g_guest_wait_us.exchange(0));
		const u64 present_start_us = get_system_time();
		const bool presented = renderer->present_frame(info);
		rsx::pacing::g_gpu_wait_us.store(0);
		rsx::pacing::g_event_wait_us.store(0);

		m_pump->eng_interrupt_mask.clear(rsx::display_interrupt);

		if (m_async_flip_request.requested & flip_request::any)
		{
			// Deferred flip
			if (info.emu_flip)
			{
				m_async_flip_request.requested.clear(flip_request::emu_requested);
			}
			else
			{
				m_async_flip_request.requested.clear(flip_request::native_ui);
			}
		}

		if (info.emu_flip)
		{
			m_pump->performance_counters.sampled_frames++;

			if (m_pause_after_x_flips && m_pause_after_x_flips-- == 1)
			{
				Emu.Pause();
			}
		}

		last_host_flip_timestamp = get_system_time();

		if (presented && info.emu_flip && g_cfg.video.log_frame_pacing)
		{
			track_frame_pacing(last_host_flip_timestamp, static_cast<u32>(last_host_flip_timestamp - present_start_us), gpu_wait_us, event_wait_us, guest_wait_us);
		}

		if (presented)
		{
			renderer->post_present();
		}

		// Check for display config change
		if (m_pump->renderer_info() != renderer->configured_logical_id())
		{
			m_pump->request_renderer_update();
		}
	}

#ifdef _WIN32
	// rpcs3-fabled: the compositor's own clock, logged after each pacing summary. A game window that is not in
	// exclusive fullscreen is shown by the Desktop Window Manager, which composes at its display's refresh. If a
	// display path composes fewer frames than its nominal rate, or misses or drops them, the game's presents
	// wait on that, and the compositor's own counters say so. Rates are per second over the time since the
	// last line, so a load gap between pacing windows does not skew them. dwmapi is loaded at run time: no new
	// link dependency.
	static void log_compositor_timing()
	{
		using timing_fn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
		static const timing_fn get_timing = []() -> timing_fn
		{
			const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
			return dwm ? reinterpret_cast<timing_fn>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) : nullptr;
		}();

		if (!get_timing)
		{
			return;
		}

		DWM_TIMING_INFO info{};
		info.cbSize = sizeof(info);

		if (FAILED(get_timing(nullptr, &info)))
		{
			return;
		}

		static DWM_TIMING_INFO last{};
		LARGE_INTEGER qpf{};
		QueryPerformanceFrequency(&qpf);

		if (last.cbSize && info.qpcVBlank > last.qpcVBlank && qpf.QuadPart)
		{
			const double secs = static_cast<double>(info.qpcVBlank - last.qpcVBlank) / qpf.QuadPart;
			perf_log.notice("Compositor: refresh %u/%u (period %.3f ms), compose %u/%u | per second over %.1f s: %.2f refreshes, %.2f frames composed, %.2f missed, %.2f dropped",
				info.rateRefresh.uiNumerator, info.rateRefresh.uiDenominator, info.qpcRefreshPeriod * 1000. / qpf.QuadPart,
				info.rateCompose.uiNumerator, info.rateCompose.uiDenominator, secs,
				(info.cRefresh - last.cRefresh) / secs, (info.cFrame - last.cFrame) / secs,
				(info.cFramesMissed - last.cFramesMissed) / secs, (info.cFramesDropped - last.cFramesDropped) / secs);
		}

		last = info;
	}
#endif

	// rpcs3-fabled: the window title shows frames per second, which hides judder inside a second.
	// This logs the spread of present-to-present intervals instead. "Late" is relative to the median
	// interval, so it means the same on a 48 Hz panel and a 60 Hz TV.
	void display_engine::track_frame_pacing(u64 now_us, u32 present_us, u32 gpu_wait_us, u32 event_wait_us, u32 guest_wait_us)
	{
		const u64 last_us = std::exchange(m_pacing_last_us, now_us);

		// A gap of over a second is a load or a pause, not a frame: start a new window
		if (!last_us || now_us - last_us > 1'000'000)
		{
			m_pacing_intervals_us.clear();
			m_pacing_samples.clear();
			m_pacing_window_start_us = now_us;
			return;
		}

		const u32 interval_us = static_cast<u32>(now_us - last_us);
		m_pacing_intervals_us.push_back(interval_us);
		m_pacing_samples.push_back({interval_us, m_pacing_limiter_us, present_us, gpu_wait_us, event_wait_us, guest_wait_us});

		// The 5 s summary says a long frame happened, not when. Logging each one on its own line gives its
		// time (the line's timestamp, at the frame's end), so it can be matched to what the game did then.
		// 50 ms is three refreshes at 60 Hz: far longer than one missed refresh, and rare enough to log.
		if (interval_us > 50'000)
		{
			perf_log.notice("Long frame: %.1f ms (limiter sleep %.1f, present %.1f, gpu wait %.1f, event wait %.1f, guest wait %.1f)", interval_us / 1000., m_pacing_limiter_us / 1000., present_us / 1000., gpu_wait_us / 1000., event_wait_us / 1000., guest_wait_us / 1000.);
		}

		const u64 window_us = now_us - m_pacing_window_start_us;

		if (window_us < 5'000'000)
		{
			return;
		}

		auto& v = m_pacing_intervals_us;
		std::sort(v.begin(), v.end());

		const usz n = v.size();
		const u32 median = v[n / 2];
		u64 sum = 0;
		usz late = 0;      // over 1.5x the median: a frame held at least one extra refresh
		usz very_late = 0; // over 2.5x the median

		for (const u32 x : v)
		{
			sum += x;
			late += x * 2 > median * 3;
			very_late += x * 2 > median * 5;
		}

		perf_log.notice("Frame pacing: %u frames in %.2f s (%.2f fps) | interval mean %.2f ms, p50 %.2f, p99 %.2f, max %.2f | late (>1.5x p50) %u, very late (>2.5x p50) %u",
			n, window_us / 1e6, n * 1e6 / window_us, sum / 1000. / n, median / 1000., v[std::min(n - 1, n * 99 / 100)] / 1000., v[n - 1] / 1000., late, very_late);

		// Where the time went, overall and in the late frames. A late frame is put down to whichever of the
		// four parts of its interval was largest: "present" means the host waited on the swapchain (with
		// VSync, the display had no free image), "limiter" the frame limiter's own sleep, "gpu wait" the
		// renderer blocked on the GPU between presents, "work" the guest and RSX work (the emulator was slow).
		u64 limiter_sum = 0, present_sum = 0, gpu_sum = 0;
		u32 present_max = 0, gpu_max = 0;
		usz late_present = 0, late_limiter = 0, late_gpu = 0, late_work = 0;

		for (const pacing_sample& s : m_pacing_samples)
		{
			limiter_sum += s.limiter_us;
			present_sum += s.present_us;
			gpu_sum += s.gpu_wait_us;
			present_max = std::max(present_max, s.present_us);
			gpu_max = std::max(gpu_max, s.gpu_wait_us);

			if (s.interval_us * 2 > median * 3)
			{
				const u32 work = s.interval_us - std::min(s.interval_us, s.limiter_us + s.present_us + s.gpu_wait_us);
				const u32 top = std::max({s.present_us, s.limiter_us, s.gpu_wait_us, work});

				if (top == s.present_us)
					late_present++;
				else if (top == s.limiter_us)
					late_limiter++;
				else if (top == s.gpu_wait_us)
					late_gpu++;
				else
					late_work++;
			}
		}

		const usz ns = std::max<usz>(m_pacing_samples.size(), 1);
		perf_log.notice("Frame time split: limiter sleep mean %.2f ms, present mean %.2f ms (max %.2f), gpu wait mean %.2f ms (max %.2f), work mean %.2f ms | late frames by largest part: present %u, limiter %u, gpu wait %u, work %u",
			limiter_sum / 1000. / ns, present_sum / 1000. / ns, present_max / 1000., gpu_sum / 1000. / ns, gpu_max / 1000.,
			(sum - std::min(sum, limiter_sum + present_sum + gpu_sum)) / 1000. / ns,
			late_present, late_limiter, late_gpu, late_work);

		// The same frames with "work" taken apart: "guest wait" is RSX with nothing to draw (the game's own
		// threads were slow, or the game waited for its vblank), "event wait" is RSX spinning on a GPU event
		// (readbacks), "rsx busy" is what is left (RSX's own processing). A late frame is put down to the
		// largest of all six parts. Kept as its own line so the line above reads the same for older tools.
		u64 event_sum = 0, guest_sum = 0, busy_sum = 0;
		u32 event_max = 0, guest_max = 0, busy_max = 0;
		usz lw_present = 0, lw_limiter = 0, lw_gpu = 0, lw_event = 0, lw_guest = 0, lw_busy = 0;

		for (const pacing_sample& s : m_pacing_samples)
		{
			const u32 work = s.interval_us - std::min(s.interval_us, s.limiter_us + s.present_us + s.gpu_wait_us);
			const u32 ev_us = std::min(work, s.event_wait_us);
			const u32 guest_us = std::min(work - ev_us, s.guest_wait_us);
			const u32 busy_us = work - ev_us - guest_us;

			event_sum += ev_us;
			guest_sum += guest_us;
			busy_sum += busy_us;
			event_max = std::max(event_max, ev_us);
			guest_max = std::max(guest_max, guest_us);
			busy_max = std::max(busy_max, busy_us);

			if (s.interval_us * 2 > median * 3)
			{
				const u32 top = std::max({s.present_us, s.limiter_us, s.gpu_wait_us, ev_us, guest_us, busy_us});

				if (top == s.present_us)
					lw_present++;
				else if (top == s.limiter_us)
					lw_limiter++;
				else if (top == s.gpu_wait_us)
					lw_gpu++;
				else if (top == ev_us)
					lw_event++;
				else if (top == guest_us)
					lw_guest++;
				else
					lw_busy++;
			}
		}

		perf_log.notice("Frame work split: guest wait mean %.2f ms (max %.2f), event wait mean %.2f ms (max %.2f), rsx busy mean %.2f ms (max %.2f) | late frames by largest part: present %u, limiter %u, gpu wait %u, event wait %u, guest wait %u, rsx busy %u",
			guest_sum / 1000. / ns, guest_max / 1000., event_sum / 1000. / ns, event_max / 1000., busy_sum / 1000. / ns, busy_max / 1000.,
			lw_present, lw_limiter, lw_gpu, lw_event, lw_guest, lw_busy);

#ifdef _WIN32
		log_compositor_timing();
#endif

		v.clear();
		m_pacing_samples.clear();
		m_pacing_window_start_us = now_us;
	}

	void display_engine::post_vblank_event(u64 post_event_time)
	{
		vblank_count++;

		if (m_pump->isHLE)
		{
			if (auto ptr = m_pump->vblank_handler)
			{
				m_pump->intr_thread->cmd_list
				({
					{ ppu_cmd::set_args, 1 }, u64{1},
					{ ppu_cmd::lle_call, ptr },
					{ ppu_cmd::sleep, 0 }
				});

				m_pump->intr_thread->cmd_notify.store(1);
				m_pump->intr_thread->cmd_notify.notify_one();
			}
		}
		else
		{
			// Broadcast vblank event to all context listeners.
			rsx::simple_array<u32> lv2_ids;
			m_pump->for_each_context([&](context* ctx)
			{
				if (ctx->fw.driver_info)
				{
					lv2_ids.push_back(ctx->id());
				}
			});

			const u64 guest_time = get_guest_system_time(post_event_time);
			for (const u32 id : lv2_ids)
			{
				sys_rsx_context_attribute(id, 0xFED, 1, guest_time, 0, 0);
			}
		}
	}

	void display_engine::start_vblank_thread()
	{
		g_fxo->get<vblank_thread>().set_thread(std::shared_ptr<named_thread<std::function<void()>>>(new named_thread<std::function<void()>>("VBlank Thread"sv, [this]() -> void
		{
#ifdef __linux__
			constexpr u32 host_min_quantum = 10;
#else
			constexpr u32 host_min_quantum = 500;
#endif
			u64 start_time = get_system_time();

			u64 vblank_rate = g_cfg.video.vblank_rate;
			u64 vblank_period = 1'000'000 + u64{g_cfg.video.vblank_ntsc.get()} * 1000;

			u64 local_vblank_count = 0;

			// TODO: exit condition
			while (!m_pump->is_stopped() && !m_pump->has_unsent_gcm_events() && thread_ctrl::state() != thread_state::aborting)
			{
				// Get current time
				const u64 current = get_system_time();

				// Calculate the time at which we need to send a new VBLANK signal
				const u64 post_event_time = start_time + (local_vblank_count + 1) * vblank_period / vblank_rate;

				// Calculate time remaining to that time (0 if we passed it)
				const u64 wait_for = current >= post_event_time ? 0 : post_event_time - current;

#ifdef __linux__
				const u64 wait_sleep = wait_for;
#else
				// Substract host operating system min sleep quantom to get sleep time
				const u64 wait_sleep = wait_for - u64{wait_for >= host_min_quantum} * host_min_quantum;
#endif

				if (!wait_for)
				{
					{
						local_vblank_count++;

						if (local_vblank_count == vblank_rate)
						{
							// Advance start_time to the moment of the current VBLANK
							// Which is the last VBLANK event in this period
							// This is in order for multiplication by ratio above to use only small numbers
							start_time += vblank_period;
							local_vblank_count = 0;

							// We have a rare chance to update settings without losing precision whenever local_vblank_count is 0
							vblank_rate = g_cfg.video.vblank_rate;
							vblank_period = 1'000'000 + u64{g_cfg.video.vblank_ntsc.get()} * 1000;
						}

						post_vblank_event(post_event_time);
					}
				}
				else if (wait_sleep)
				{
					thread_ctrl::wait_for(wait_sleep);
				}
				else if (wait_for >= host_min_quantum / 3 * 2)
				{
					std::this_thread::yield();
				}

				if (Emu.IsPaused())
				{
					// Save the difference before pause
					start_time = get_system_time() - start_time;

					while (Emu.IsPaused() && !m_pump->is_stopped())
					{
						thread_ctrl::wait_for(5'000);
					}

					// Restore difference
					start_time = get_system_time() - start_time;
				}
			}
		})));
	}

	void display_engine::stop_vblank_thread()
	{
		g_fxo->get<vblank_thread>() = thread_state::finished;
	}

	f64 display_engine::cached_refresh_rate()
	{
		constexpr u64 uses_per_query = 512;

		f64 result = m_cached_display_rate;
		u64 count = m_display_rate_fetch_count++;

		while (true)
		{
			if (count % 512 == 0)
			{
				result = m_output->refresh_rate();
				m_cached_display_rate.store(result);
				m_display_rate_fetch_count += uses_per_query; // Notify users of the new value
				break;
			}

			const u64 new_count = m_display_rate_fetch_count;
			const f64 new_cached = m_cached_display_rate;

			if (result == new_cached && count / uses_per_query == new_count / uses_per_query)
			{
				break;
			}

			// An update might have gone through
			count = new_count;
			result = new_cached;
		}

		return result;
	}

	void display_engine::evaluate_cpu_usage_reduction_limits()
	{
		const u64 max_preempt_count = g_cfg.core.max_cpu_preempt_count_per_frame;
		if (!max_preempt_count)
		{
			frame_times.clear();
			lv2_obj::set_yield_frequency(0, 0);
			return;
		}

		const u64 current_time = get_system_time();
		const u64 current_tsc = utils::get_tsc();

		if (frame_times.size() < power_mgmt::frame_history_length)
		{
			lv2_obj::set_yield_frequency(0, 0);
			frame_times.push_back(frame_time_t{0, current_time, current_tsc});
			return;
		}

		const auto stats = power_mgmt::collect_frame_pacing_stats(frame_times, current_time);
		const auto targets = power_mgmt::get_pacing_targets(g_cfg.video.vblank_rate * 10);

		const bool can_raise = stats.settled && !stats.hard_fails && stats.fails < 6 && power_mgmt::match_pacing_target(targets, stats.fps_10, 3, 4);

		const bool sudden_fps_drop = stats.last_frame_hard_fail &&
			stats.preempt_drops < stats.preempt_raises + stats.hard_fails &&
			(stats.fails > 13 || stats.hard_fails > 2 || !power_mgmt::match_pacing_target(targets, stats.fps_10, 20, 30));

		const u64 old_preempt_count = std::min<u64>(frame_times.back().preempt_count, max_preempt_count);
		u64 preempt_count = old_preempt_count;
		bool hard_measures_taken = false;

		if (can_raise)
		{
			if (prevent_preempt_increase_tickets)
			{
				prevent_preempt_increase_tickets--;
			}
			else
			{
				preempt_count = std::min<u64>(preempt_count + 4, max_preempt_count);
			}
		}
		else if (stats.settled || sudden_fps_drop)
		{
			preempt_count -= std::min<u64>(preempt_count, 10);

			if ((stats.hard_fails > 2 || stats.fails > 20) && stats.last_frame_hard_fail)
			{
				hard_measures_taken = preempt_count > 1;
				preempt_count = preempt_count * 7 / 8;
				prevent_preempt_increase_tickets = 10;
			}
			else
			{
				prevent_preempt_increase_tickets = std::max<u32>(7, prevent_preempt_increase_tickets);
			}
		}

		perf_log.trace("CPU preemption control: settled=%d, preempt_count=%llu, fails=%u, hard=%u, avg_frame_time=%llu, raised=%u, lowered=%u, taken=%u",
			stats.settled, preempt_count, stats.fails, stats.hard_fails, stats.avg_frame_time, stats.preempt_raises, stats.preempt_drops, ::g_lv2_preempts_taken.load());

		if (hard_measures_taken)
		{
			preempt_fail_old_preempt_count = std::max<u64>(preempt_fail_old_preempt_count, old_preempt_count);
		}
		else if (preempt_fail_old_preempt_count)
		{
			perf_log.error("Lowering current preemption count significantly due to a performance drop, if this issue persists frequently consider lowering max preemptions count to 'new-count' or lower. (old-count=%llu, new-count=%llu)", preempt_fail_old_preempt_count, preempt_count);
			preempt_fail_old_preempt_count = 0;
		}

		if (!preempt_count)
		{
			lv2_obj::set_yield_frequency(0, 0);
		}
		else
		{
			const u64 tsc_diff = current_tsc - frame_times.back().tsc;
			const u64 time_diff = current_time - frame_times.back().timestamp;
			const u64 preempt_diff = tsc_diff * (1'000'000 / 30) / (time_diff * preempt_count);

			// Stop yielding near the end of the frame so a sudden performance drop backs off instead of stuttering
			const auto target = power_mgmt::match_pacing_target(targets, stats.fps_10, 30, 40);
			const u64 yield_window_tsc = target
				? tsc_diff * (1'000'000 * target->yield_pct / (target->fps_10 * 10)) / time_diff
				: tsc_diff * 88 / 100;

			lv2_obj::set_yield_frequency(preempt_diff, current_tsc + yield_window_tsc);
		}

		frame_times.pop_front();
		frame_times.push_back(frame_time_t{preempt_count, current_time, current_tsc});
	}

	void vblank_thread::set_thread(std::shared_ptr<named_thread<std::function<void()>>> thread)
	{
		std::swap(m_thread, thread);
	}

	vblank_thread& vblank_thread::operator=(thread_state state)
	{
		if (m_thread)
		{
			*m_thread = state;
		}

		return *this;
	}
}
