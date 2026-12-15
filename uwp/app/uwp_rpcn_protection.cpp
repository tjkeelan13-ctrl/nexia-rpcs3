#include "uwp_rpcn_protection.h"
#include "winrt_min.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>

namespace uwp_rpcn_protection
{
	namespace
	{
		using namespace std::chrono_literals;
		using clock_type = std::chrono::steady_clock;
		constexpr UINT32 max_bytes = 32 * 1024;
		constexpr wchar_t provider_class[] = L"Windows.Security.Cryptography.DataProtection.DataProtectionProvider";
		constexpr wchar_t descriptor[] = L"LOCAL=user";

		// WinRT ABI prefixes from Windows.Storage.Streams, Windows.Foundation,
		// Windows.Security.Cryptography.DataProtection, and robuffer.h. The
		// MinGW toolchain lacks the SDK projections. IBufferByteAccess derives
		// directly from IUnknown, unlike the other interfaces below.
		struct buffer : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE get_Capacity(UINT32*) = 0;
			virtual HRESULT STDMETHODCALLTYPE get_Length(UINT32*) = 0;
			virtual HRESULT STDMETHODCALLTYPE put_Length(UINT32) = 0;
		};
		struct buffer_factory : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE Create(UINT32, buffer**) = 0;
		};
		struct byte_access : IUnknown
		{
			virtual HRESULT STDMETHODCALLTYPE Buffer(BYTE**) = 0;
		};
		struct operation : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE put_Completed(IUnknown*) = 0;
			virtual HRESULT STDMETHODCALLTYPE get_Completed(IUnknown**) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetResults(buffer**) = 0;
		};
		struct async_info : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32*) = 0;
			virtual HRESULT STDMETHODCALLTYPE get_Status(INT32*) = 0;
			virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT*) = 0;
			virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
			virtual HRESULT STDMETHODCALLTYPE Close() = 0;
		};
		struct provider : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE ProtectAsync(buffer*, operation**) = 0;
			virtual HRESULT STDMETHODCALLTYPE UnprotectAsync(buffer*, operation**) = 0;
		};
		struct provider_factory : IInspectable
		{
			virtual HRESULT STDMETHODCALLTYPE CreateOverloadExplicit(HSTRING, provider**) = 0;
		};
		constexpr GUID iid_buffer_factory{0x71af914d, 0xc10f, 0x484b, {0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27}};
		constexpr GUID iid_bytes{0x905a0fef, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
		constexpr GUID iid_async_info{0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
		constexpr GUID iid_provider{0x09639948, 0xed22, 0x4270, {0xbd, 0x1c, 0x6d, 0x72, 0xc0, 0x0f, 0x87, 0x87}};
		constexpr GUID iid_provider_factory{0xadf33dac, 0x4932, 0x4cdf, {0xac, 0x41, 0x72, 0x14, 0x33, 0x35, 0x14, 0xca}};

		template <typename T>
		struct ref
		{
			T* ptr{};
			ref() = default;
			ref(const ref&) = delete;
			ref& operator=(const ref&) = delete;
			~ref() { if (ptr) ptr->Release(); }
			bool query(IUnknown* source, const GUID& iid)
			{
				return source && SUCCEEDED(source->QueryInterface(iid, reinterpret_cast<void**>(&ptr))) && ptr;
			}
		};

		bool create_provider(bool protect, ref<provider>& result)
		{
			HSTRING_HEADER header{};
			HSTRING name{};
			if (protect)
			{
				ref<provider_factory> factory;
				return SUCCEEDED(winrt_min::get_factory(provider_class, iid_provider_factory, &factory.ptr)) && factory.ptr &&
					SUCCEEDED(WindowsCreateStringReference(descriptor, static_cast<UINT32>(std::size(descriptor) - 1), &header, &name)) &&
					SUCCEEDED(factory.ptr->CreateOverloadExplicit(name, &result.ptr)) && result.ptr;
			}
			// UnprotectAsync requires the default constructor.
			ref<IInspectable> instance;
			return SUCCEEDED(WindowsCreateStringReference(provider_class, static_cast<UINT32>(std::size(provider_class) - 1), &header, &name)) &&
				SUCCEEDED(RoActivateInstance(name, &instance.ptr)) && result.query(instance.ptr, iid_provider);
		}

		void wipe(void* data, std::size_t count)
		{
			auto* bytes = static_cast<volatile BYTE*>(data);
			while (count--) *bytes++ = 0;
		}

		struct request
		{
			const clock_type::time_point deadline = clock_type::now() + 4s;
			std::string input, result;
			std::mutex mutex;
			std::condition_variable done;
			bool finished = false;
			~request()
			{
				wipe(input.data(), input.size());
				wipe(result.data(), result.size());
			}
		};

		void transform(request& job, bool protect)
		{
			ref<provider> crypt;
			ref<buffer_factory> factory;
			ref<buffer> source, destination;
			ref<byte_access> source_access, destination_access;
			ref<operation> op;
			ref<async_info> info;
			BYTE* input = nullptr;
			UINT32 source_capacity = 0;
			const auto size = static_cast<UINT32>(job.input.size());
			if (!create_provider(protect, crypt) ||
				FAILED(winrt_min::get_factory(L"Windows.Storage.Streams.Buffer", iid_buffer_factory, &factory.ptr)) || !factory.ptr ||
				FAILED(factory.ptr->Create(size, &source.ptr)) || !source.ptr ||
				FAILED(source.ptr->get_Capacity(&source_capacity)) || source_capacity < size || FAILED(source.ptr->put_Length(size)) ||
				!source_access.query(source.ptr, iid_bytes) || FAILED(source_access.ptr->Buffer(&input)) || !input ||
				clock_type::now() >= job.deadline) return;

			std::memcpy(input, job.input.data(), size);
			wipe(job.input.data(), size);
			const HRESULT hr = protect ? crypt.ptr->ProtectAsync(source.ptr, &op.ptr) : crypt.ptr->UnprotectAsync(source.ptr, &op.ptr);
			if (FAILED(hr) || !op.ptr)
			{
				wipe(input, size);
				return;
			}
			if (!info.query(op.ptr, iid_async_info)) return;
			INT32 status = 0; // Started
			for (;;)
			{
				if (FAILED(info.ptr->get_Status(&status)) || clock_type::now() >= job.deadline)
				{
					// Cancellation is advisory. Do not mutate an in-flight input
					// buffer or Close an operation still owned by the provider.
					info.ptr->Cancel();
					return;
				}
				if (status != 0) break;
				std::this_thread::sleep_for(2ms);
			}
			wipe(input, size);
			const bool success = status == 1 && SUCCEEDED(op.ptr->GetResults(&destination.ptr));
			info.ptr->Close();
			if (!success || !destination.ptr) return;

			BYTE* output = nullptr;
			UINT32 length = 0, capacity = 0;
			if (FAILED(destination.ptr->get_Length(&length)) || !length || length > max_bytes ||
				FAILED(destination.ptr->get_Capacity(&capacity)) || length > capacity ||
				!destination_access.query(destination.ptr, iid_bytes) || FAILED(destination_access.ptr->Buffer(&output)) || !output) return;
			job.result.assign(reinterpret_cast<const char*>(output), length);
			wipe(output, length);
		}

		// Keep WinRT activation, completion and release on the same MTA.
		// If activation itself hangs, caller storage is never retained and
		// the cap prevents unbounded worker creation on repeated retries.
		std::atomic<unsigned> workers{};
		bool run(std::string_view input, std::string& output, bool protect)
		{
			if (input.empty() || input.size() > max_bytes) return false;
			if (workers.fetch_add(1) >= 2)
			{
				--workers;
				return false;
			}
			auto job = std::make_shared<request>();
			job->input.assign(input);
			std::thread([job, protect]
			{
				if (SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)))
				{
					transform(*job, protect);
					RoUninitialize();
				}
				--workers;
				{
					std::lock_guard guard(job->mutex);
					job->finished = true;
				}
				job->done.notify_one();
			}).detach();
			std::unique_lock guard(job->mutex);
			if (!job->done.wait_until(guard, job->deadline, [&] { return job->finished; }) ||
				clock_type::now() >= job->deadline || job->result.empty()) return false;
			wipe(output.data(), output.size());
			output.assign(job->result);
			return true;
		}
	}

	bool seal(std::string_view plaintext, std::string& protected_bytes)
	{
		return run(plaintext, protected_bytes, true);
	}

	bool open(std::string_view protected_bytes, std::string& plaintext)
	{
		return run(protected_bytes, plaintext, false);
	}
}
