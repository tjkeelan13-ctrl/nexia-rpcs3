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

		template<typename Submit>
		Result issue(Submit submit)
		{
			if (failure == Result{}) failure = submit();
			return failure;
		}
	};

	// For an untimed wait on an accepted submission, poll briefly and then
	// use the driver's blocking wait. A slice timeout never retires the work.
	template<typename Result, typename Poll, typename Wait>
	Result wait_accepted(Result submission, Result pending, Result timeout, Poll poll, Wait wait)
	{
		if (submission != Result{}) return submission;
		for (unsigned spin = 0; spin < 128; ++spin)
		{
			const Result status = poll();
			if (status != pending) return status;
		}
		for (;;)
		{
			const Result status = wait();
			if (status != timeout) return status;
		}
	}
}
