#pragma once

namespace uwp_vk
{
	// Serialised by the graphics submit lock. A rejected batch may have
	// contained a signal required by the next batch, even on another queue.
	// Keep accepted fences live, but block dependent work until a new device.
	template<typename Result>
	struct submission_gate
	{
		Result failure{};

		void reject(Result result)
		{
			if (failure == Result{}) failure = result;
		}

		template<typename Submit>
		Result issue(Submit submit)
		{
			if (failure == Result{}) failure = submit();
			return failure;
		}
	};

	// An immediate handoff will wait for publication on the very next
	// line. Submit that group on the RSX thread after draining prior DMA.
	constexpr bool submit_inline(bool dma_ready, bool lbp2, bool immediate)
	{
		return !dma_ready || (lbp2 && immediate);
	}

	// A descheduled waiter can come back long after its timeout, with a
	// signalled fence. Only recheck timeouts, never mask driver failures.
	template<typename Result, typename Poll>
	Result recheck_timeout(Result status, Result pending, Result timeout, Poll poll)
	{
		if (status != timeout) return status;
		const auto current = poll();
		return current == pending ? timeout : current;
	}

	// For a mandatory wait on accepted work, poll briefly then block in
	// 10 ms slices up to the ordinary 10 s frame budget. On exhaustion
	// the caller must drain the work before reusing any of its resources.
	inline constexpr unsigned wait_slices = 1000;
	template<typename Result, typename Poll, typename Wait>
	Result wait_accepted(Result submission, Result pending, Result timeout, Poll poll, Wait wait)
	{
		if (submission != Result{}) return submission;
		for (unsigned spin = 0; spin < 128; ++spin)
		{
			const Result status = poll();
			if (status != pending) return status;
		}
		for (unsigned slice = 0; slice < wait_slices; ++slice)
		{
			const Result status = wait();
			if (status != timeout) return status;
		}
		return recheck_timeout(timeout, pending, timeout, poll);
	}

	// A timeout or allocation failure from a fence operation is no proof
	// that its submission finished. Only true device loss can bypass drain.
	template<typename Result, typename Retry, typename Recover, typename Drain>
	Result finish_pending(Result status, Result timeout, Result lost, Retry retry, Recover recover, Drain drain)
	{
		if (status == timeout) status = retry();
		if (status == Result{}) return status;
		recover(status);
		if (status != lost) drain();
		return status;
	}
}
