#include "stdafx.h"
#ifdef RPCS3_UWP
#include "uwp/app/uwp_compile_work.h"
#include "uwp/app/uwp_scene_prediction.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_impact.h"
#include <chrono>
#include <mutex>
#include <cstdio>
#endif
#include "VKProgramPipeline.h"
#include "VKResourceManager.h"
#include "vkutils/descriptors.h"
#include "vkutils/device.h"
#include "vkutils/image.h"
#include "vkutils/sampler.h"

#include "../Program/SPIRVCommon.h"

#ifdef RPCS3_UWP
#include "Crypto/sha256.h"
#include "Emu/system_utils.hpp"
#include "Utilities/File.h"
#include "uwp/app/uwp_spirv_cache.h"
#include "uwp/app/uwp_shader_exit.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace uwp_shader
{
	bool replace_cache_file(const std::string& path, const void* data, std::size_t size);
	static std::mutex session_lock;
	static std::shared_ptr<spirv_cache> active_spirv;

	static std::shared_ptr<spirv_cache> current_spirv()
	{
		std::lock_guard lock(session_lock);
		return active_spirv;
	}

	static bool shader_digest(std::string_view bytes, spirv_cache::digest& hash)
	{
		return mbedtls_sha256_ret(reinterpret_cast<const u8*>(bytes.data()), bytes.size(), hash.data(), 0) == 0;
	}

	static unsigned shader_pack_limit(std::string_view title = {})
	{
		const auto probe = rpcs3::utils::g_uwp_app_memory;
		u64 limit = 0;
		const auto used = probe ? probe(&limit) : 0;
		const auto reserve = (std::max<u64>)(1280, rpcs3::utils::uwp_compile_gate::headroom_mb);
		return used && limit > used ? spirv_cache::pack_limit(limit - used, reserve << 20, title) : 0u;
	}

	std::shared_ptr<spirv_cache> begin_spirv_cache(std::string_view title)
	{
		spirv_hits = spirv_misses = spirv_added = spirv_invalid = 0;
		spirv_full = spirv_rejected = spirv_duplicate = spirv_bytes = 0;
		const auto path = spirv_path(spirv_root, title);
		const auto limit = shader_pack_limit(title);
		if (path.empty() || spirv_abi.empty() || !limit || fs::is_symlink(fs::get_parent_dir(path)) ||
			fs::is_symlink(path)) return {};

		// SPIRVCommon.cpp uses Vulkan 1.2, SPIR-V 1.5, optimization off.
		// Bind the exact compiler build too. A change in game code is safe
		// only if it produces the very same GLSL and execution model.
		spirv_cache::digest abi{};
		if (!shader_digest("glslang/vk12/spv15/no-opt/1/" + spirv_abi + "/" + std::string(title), abi)) return {};
		unsigned packs = 1;
		while (packs < limit && !fs::is_symlink(spirv_cache::pack_path(path, packs))) ++packs;
		auto cache = std::make_shared<spirv_cache>(path, abi, shader_digest, packs - 1);
		const auto start = std::chrono::steady_clock::now();
		for (unsigned bank = 0; bank < cache->packs(); ++bank)
		{
			const auto file = cache->filename(bank);
			fs::stat_t stat{};
			if (!fs::get_stat(file, stat)) continue;
			if (stat.is_directory || stat.is_symlink) continue;
			fs::file input{file};
			if (input && stat.size > spirv_cache::overhead && stat.size <= spirv_cache::capacity[bank])
			{
				std::string bytes(static_cast<usz>(stat.size), 0);
				DWORD read = 0;
				if (!ReadFile(input.get_handle(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) ||
					read != bytes.size() || !cache->restore(bytes, bank)) ++spirv_invalid;
			}
			else ++spirv_invalid;
		}
		rsx_log.notice("UWP: SPIR-V restored %u bytes in %u ms", spirv_bytes.load(),
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
		std::lock_guard lock(session_lock);
		active_spirv = cache;
		return cache;
	}

	void end_spirv_cache(const std::shared_ptr<spirv_cache>& session)
	{
		{
			std::lock_guard lock(session_lock);
			if (active_spirv != session) return;
			active_spirv.reset();
		}
		rsx_log.notice("UWP: SPIR-V capacity skips %u, rejected %u, duplicates %u, packed bytes %u",
			spirv_full.load(), spirv_rejected.load(), spirv_duplicate.load(), spirv_bytes.load());
		using clock = std::chrono::steady_clock;
		const auto ms = [](auto duration) { return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count(); };
		const auto begin = clock::now();
		uwp_shader_exit::summary result{};
		result.avoided_bytes = session->consolidate_additions();
		rsx_log.notice("UWP: SPIR-V avoided %u planned bytes", result.avoided_bytes);
		const auto dir = fs::get_parent_dir(session->path);
		for (unsigned bank = 0; bank < session->packs(); ++bank)
		{
			if (!session->pending(bank)) continue;
			if (!shader_pack_limit())
			{
				rsx_log.notice("UWP: SPIR-V snapshot blocked by memory");
				result.failures |= uwp_shader_exit::memory_stop;
				break;
			}
			const auto start = clock::now();
			const auto bytes = session->snapshot(bank);
			const auto packed = clock::now();
			result.snapshot_ms += ms(packed - start);
			if (bytes.empty())
			{
				rsx_log.warning("UWP: SPIR-V snapshot unavailable");
				result.failures |= uwp_shader_exit::snapshot_failed;
				continue;
			}
			const auto file = session->filename(bank);
			fs::device_stat st{};
			const bool allowed = fs::create_path(dir) && !fs::is_symlink(dir) && !fs::is_symlink(file) && fs::statfs(dir, st) &&
				spirv_cache::fits(bytes.size(), fs::get_dir_size(dir, 4096), st.avail_free);
			const auto checked = clock::now();
			const bool saved = allowed && replace_cache_file(file, bytes.data(), bytes.size());
			const auto committed = clock::now();
			result.quota_ms += ms(checked - packed);
			result.commit_ms += ms(committed - checked);
			if (saved)
			{
				result.saved_bytes += bytes.size();
				++result.saved_banks;
			}
			else result.failures |= allowed ? uwp_shader_exit::write_failed : uwp_shader_exit::blocked;
			rsx_log.notice("UWP: SPIR-V pack %u bytes, %u ms snapshot, %u ms quota, %u ms commit, %s",
				bytes.size(), ms(packed - start), ms(checked - packed), ms(committed - checked),
				!allowed ? "blocked" : saved ? "saved" : "failed");
		}
		uwp_shader_exit::stats.publish(result, ms(clock::now() - begin));
	}
}

u32 g_uwp_desc_pool_max = 4096;
// New vertex/fragment programs are only decompiled on the RSX thread; their GLSL -> SPIR-V
// compile (~12 ms each on the Xbox, dozens at once when a room loads) runs on the pipeline
// compiler threads. LocalState/sync_shader_compile turns it off (uwp_main.cpp).
bool g_uwp_deferred_shader_compile = true;
#endif

namespace vk
{
#ifdef RPCS3_UWP
	extern atomic_t<u64> g_uwp_pipelines_created; // VKPipelineCompiler.cpp
#endif

	namespace glsl
	{
		using namespace ::glsl;

		bool operator == (const descriptor_slot_t& a, const VkDescriptorImageInfoEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorImageInfoEx>(&a);
			return !!ptr &&
				ptr->resourceId == b.resourceId &&
				ptr->imageView == b.imageView &&
				ptr->sampler == b.sampler &&
#ifdef RPCS3_UWP
				ptr->uwp_view == b.uwp_view && ptr->uwp_sampler == b.uwp_sampler &&
#endif
				ptr->imageLayout == b.imageLayout;
		}

		bool operator == (const descriptor_slot_t& a, const VkDescriptorBufferInfoEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&a);
			return !!ptr &&
				ptr->resourceId == b.resourceId &&
				ptr->buffer == b.buffer &&
				ptr->offset == b.offset &&
				ptr->range == b.range;
		}

		bool operator == (const descriptor_slot_t& a, const VkDescriptorBufferViewEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorBufferViewEx>(&a);
			return !!ptr && ptr->resourceId == b.resourceId;
		}

		bool operator == (const descriptor_slot_t& a, const std::span<const VkDescriptorImageInfoEx>& b)
		{
			const auto ptr = std::get_if<descriptor_image_array_t>(&a);
			return !!ptr && ptr->size() == b.size() && !std::memcmp(ptr->data(), b.data(), b.size_bytes());
		}

		VkDescriptorType to_descriptor_type(program_input_type type)
		{
			switch (type)
			{
			case input_type_uniform_buffer:
				return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			case input_type_texel_buffer:
				return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
			case input_type_texture:
				return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			case input_type_storage_buffer:
				return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			case input_type_storage_texture:
				return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			case input_type_attachment:
				return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
			default:
				fmt::throw_exception("Unexpected program input type %d", static_cast<int>(type));
			}
		}

		VkShaderStageFlags to_shader_stage_flags(::glsl::program_domain domain)
		{
			switch (domain)
			{
			case glsl_vertex_program:
				return VK_SHADER_STAGE_VERTEX_BIT;
			case glsl_fragment_program:
				return VK_SHADER_STAGE_FRAGMENT_BIT;
			case glsl_compute_program:
				return VK_SHADER_STAGE_COMPUTE_BIT;
			default:
				fmt::throw_exception("Unexpected domain %d", static_cast<int>(domain));
			}
		}

		const char* to_string(::glsl::program_domain domain)
		{
			switch (domain)
			{
			case glsl_vertex_program:
				return "vertex";
			case glsl_fragment_program:
				return "fragment";
			case glsl_compute_program:
				return "compute";
			default:
				fmt::throw_exception("Unexpected domain %d", static_cast<int>(domain));
			}
		}

		void shader::create(::glsl::program_domain domain, const std::string& source)
		{
			type     = domain;
			m_source = source;
		}

		VkShaderModule shader::compile()
#ifdef RPCS3_UWP
		{
			return compile_module(false);
		}

		VkShaderModule shader::compile_module(bool deferred)
#endif
		{
			ensure(m_handle == VK_NULL_HANDLE);

#ifdef RPCS3_UWP
			if (deferred && g_render_device->is_lost()) return VK_NULL_HANDLE;
			VkResult status = VK_SUCCESS;
			bool retried = false;
#endif
			const auto translate = [&]
			{
				if (spirv::compile_glsl_to_spv(m_compiled, m_source, type, ::glsl::glsl_rules_vulkan))
					return true;
				rsx_log.notice("%s", m_source);
				fmt::throw_exception("Failed to compile %s shader", to_string(type));
			};
			const auto create_module = [&]
			{
#ifdef RPCS3_UWP
				const auto& words = m_cached_words ? *m_cached_words : m_compiled;
#else
				const auto& words = m_compiled;
#endif
				VkShaderModuleCreateInfo info{};
				info.codeSize = words.size() * sizeof(u32);
				info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
				info.pCode = words.data();
				VkShaderModule module = VK_NULL_HANDLE;
				const auto result = vkCreateShaderModule(*g_render_device, &info, nullptr, &module);
				if (result != VK_SUCCESS || !module)
				{
#ifdef RPCS3_UWP
					status = result;
#endif
					return false;
				}
#ifdef RPCS3_UWP
				// Hash the module actually submitted, including restored words.
				// One digest per module, never per draw. No identity leaves the app.
				if (type == glsl_vertex_program || type == glsl_fragment_program)
					m_stage_identified = uwp_shader::shader_digest(
						std::string_view(reinterpret_cast<const char*>(info.pCode), info.codeSize), m_stage_id);
#endif
				m_handle = module;
				return true;
			};
#ifdef RPCS3_UWP
			if (auto cache = uwp_shader::current_spirv(); cache && (type == glsl_vertex_program || type == glsl_fragment_program))
			{
				const auto retry = [&]
				{
					if (status == VK_ERROR_OUT_OF_DEVICE_MEMORY || status == VK_ERROR_OUT_OF_HOST_MEMORY ||
						status == VK_ERROR_DEVICE_LOST || g_render_device->is_lost()) return false;
					rsx_log.warning("UWP: vkCreateShaderModule rejected cached %s code (VkResult=%d), retrying from source once",
						to_string(type), static_cast<s32>(status));
					retried = true;
					return true;
				};
				if (cache->resolve(type == glsl_vertex_program ? 0u : 4u, m_source, m_compiled, translate, create_module, &m_cached_words, retry))
					return m_handle;
			}
			else if (translate() && create_module()) return m_handle;

			// A terminal module error must never reach vkCreateGraphicsPipelines.
			// Preserve the actual result, including the broken-driver case
			// where the API reports success but returns a null handle.
			u32 bits = uwp_diagnostics::graphics;
			if (status == VK_ERROR_DEVICE_LOST) bits |= uwp_diagnostics::device_lost;
			if (status == VK_ERROR_OUT_OF_DEVICE_MEMORY || status == VK_ERROR_OUT_OF_HOST_MEMORY)
				bits |= uwp_diagnostics::memory_error;
			uwp_diagnostics::flags.fetch_or(bits, std::memory_order_relaxed);
			const char* reason = status == VK_SUCCESS ? "VK_SUCCESS with null handle" :
				status == VK_ERROR_OUT_OF_DEVICE_MEMORY ? "VK_ERROR_OUT_OF_DEVICE_MEMORY" :
				status == VK_ERROR_OUT_OF_HOST_MEMORY ? "VK_ERROR_OUT_OF_HOST_MEMORY" :
				status == VK_ERROR_DEVICE_LOST ? "VK_ERROR_DEVICE_LOST" : "driver failure";
			const auto message = fmt::format("UWP: vkCreateShaderModule failed for %s (%s, VkResult=%d, retry=%u)",
				to_string(type), reason, static_cast<s32>(status), static_cast<u32>(retried));
			// Compute, overlays and interpreter builds require a real module
			// immediately. They have no deferred null-result callback.
			if (!deferred) fmt::throw_exception("%s", message);
			vk::die_with_error(status == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : status, message);
			return VK_NULL_HANDLE;
#else
			translate();
			create_module();
			return m_handle;
#endif
		}

#ifdef RPCS3_UWP
		static std::mutex& shader_compile_lock(const shader* stage)
		{
			// Programs are shared by many pipelines; whichever compiler thread gets there first compiles.
			// Fold allocator page bits into the index. Distinct programs
			// at equal offsets on different pages need not serialize GLSL.
			static std::mutex s_locks[256];
			const uptr addr = reinterpret_cast<uptr>(stage);
			return s_locks[((addr >> 6) ^ (addr >> 14)) % 256];
		}

		VkShaderModule shader::compile_once()
		{
			std::lock_guard lock(shader_compile_lock(this));
			return m_handle ? m_handle : compile_module(true);
		}

		bool shader::try_compile_once(VkShaderModule& module)
		{
			std::unique_lock lock(shader_compile_lock(this), std::try_to_lock);
			if (!lock) return false;
			module = m_handle ? m_handle : compile_module(true);
			return true;
		}
#endif

		void shader::destroy()
		{
			m_source.clear();
			m_compiled.clear();
#ifdef RPCS3_UWP
			m_cached_words.reset();
			m_stage_identified = false;
#endif

			if (m_handle)
			{
				vkDestroyShaderModule(*g_render_device, m_handle, nullptr);
				m_handle = nullptr;
			}
		}

		const std::string& shader::get_source() const
		{
			return m_source;
		}

		const std::vector<u32> shader::get_compiled() const
		{
#ifdef RPCS3_UWP
			if (m_cached_words) return *m_cached_words;
#endif
			return m_compiled;
		}

		VkShaderModule shader::get_handle() const
		{
			return m_handle;
		}

		void program::init()
		{
			m_linked = false;
		}

		program::program(VkDevice dev, const VkGraphicsPipelineCreateInfo& create_info, const std::vector<program_input> &vertex_inputs, const std::vector<program_input>& fragment_inputs)
			: m_device(dev), m_info(create_info)
		{
			init();

			load_uniforms(vertex_inputs);
			load_uniforms(fragment_inputs);
		}

		program::program(VkDevice dev, const VkComputePipelineCreateInfo& create_info, const std::vector<program_input>& compute_inputs)
			: m_device(dev), m_info(create_info)
		{
			init();

			load_uniforms(compute_inputs);
		}

		program::~program()
		{
			vkDestroyPipeline(m_device, m_pipeline, nullptr);

			if (m_pipeline_layout)
			{
				vkDestroyPipelineLayout(m_device, m_pipeline_layout, nullptr);

				for (auto& set : m_sets)
				{
					set.destroy();
				}
			}
		}

		program& program::load_uniforms(const std::vector<program_input>& inputs)
		{
			ensure(!m_linked); // "Cannot change uniforms in already linked program!"

			for (auto &item : inputs)
			{
				ensure(item.set < binding_set_index_max_enum);                         // Ensure we have a valid set id
				ensure(item.location < 128u || item.type == input_type_push_constant); // Arbitrary limit but useful to catch possibly uninitialized values
				m_sets[item.set].m_inputs[item.type].push_back(item);
			}

			return *this;
		}

		program& program::link(VkPipelineCache pipeline_cache, bool separate_objects, [[maybe_unused]] bool guest_strip)
		{
			auto p_graphics_info = std::get_if<VkGraphicsPipelineCreateInfo>(&m_info);
			auto p_compute_info = !p_graphics_info ? std::get_if<VkComputePipelineCreateInfo>(&m_info) : nullptr;
			const bool is_graphics_pipe = p_graphics_info != nullptr;

			if (!is_graphics_pipe) [[ likely ]]
			{
				// We only support compute and graphics, so disable this for compute
				separate_objects = false;
			}

			if (!separate_objects)
			{
				// Collapse all sets into set 0 if validation passed
				auto& sink = m_sets[0];
				for (auto& set : m_sets)
				{
					if (&set == &sink)
					{
						continue;
					}

					for (auto& type_arr : set.m_inputs)
					{
						if (type_arr.empty())
						{
							continue;
						}

						auto type = type_arr.front().type;
						auto& dst = sink.m_inputs[type];
						dst.insert(dst.end(), type_arr.begin(), type_arr.end());

						// Clear
						type_arr.clear();
					}
				}

				sink.validate();
				sink.init(m_device);
			}
			else
			{
				for (auto& set : m_sets)
				{
					for (auto& type_arr : set.m_inputs)
					{
						if (type_arr.empty())
						{
							continue;
						}

						// Real set
						set.validate();
						set.init(m_device);
						break;
					}
				}
			}

			create_pipeline_layout();
			ensure(m_pipeline_layout);

			const auto pipe_start = std::chrono::steady_clock::now();

			if (is_graphics_pipe)
			{
#ifdef RPCS3_UWP
				for (auto& table : m_sets)
				{
					u32 descriptors = 0;
					u64 types = 0;
					for (const auto& size : table.m_descriptor_pool_sizes)
					{
						descriptors += size.descriptorCount;
						types |= 1ull << size.type;
					}

					if (uwp_descriptors::eligible(true, ::size32(table.m_descriptor_slots), descriptors))
					{
						table.m_descriptor_set.use_small_table(uwp_descriptors::immediate(types,
							vk::g_render_device->get_descriptor_update_after_bind_support()));
						constexpr u64 buffers = (1ull << VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) |
							(1ull << VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) | (1ull << VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
						const u32 title = uwp_diagnostics::game_code.load(std::memory_order_relaxed);
						constexpr u64 material = 1ull << VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
						table.m_uwp_tracked = types && !(types & ~(buffers | material)) && uwp_descriptors::track_draws(title);
						if (table.m_uwp_tracked && (types & material))
							table.m_uwp_recent.track_material_pressure();
					}
				}
#endif
				VkGraphicsPipelineCreateInfo create_info = *p_graphics_info;
				create_info.layout = m_pipeline_layout;
#ifdef RPCS3_UWP
				// Scope the driver evidence to this exact call. Dozen maps any
				// direct PSO rejection to host OOM. Never infer it from a previous
				// session, generic memory headroom, or the VkResult alone.
				const long start = guest_strip && uwp_diagnostics::redirected_mesa ? std::ftell(stderr) : -1L;
				uwp_work::graphics_call driver_call;
				const bool loading = uwp_shader::in_disk_link;
				if (loading) uwp_shader::launch19.entering();
				const auto driver_start = std::chrono::steady_clock::now();
				constexpr unsigned call_line = __LINE__ + 1;
				const auto result = vkCreateGraphicsPipelines(m_device, pipeline_cache, 1, &create_info, nullptr, &m_pipeline);
				uwp_driver_us = std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - driver_start).count();
				if (loading)
					uwp_shader::launch19.completed(uwp_driver_us, pipeline_cache != VK_NULL_HANDLE);
				if (result != VK_SUCCESS || !m_pipeline)
				{
					const auto* ia = create_info.pInputAssemblyState;
					const auto* cs = create_info.pColorBlendState;
					const auto* ms = create_info.pMultisampleState;
					const auto* ds = create_info.pDepthStencilState;
					unsigned blends = 0;
					if (cs && cs->pAttachments)
						for (unsigned i = 0; i < cs->attachmentCount && i < 4; ++i)
							if (cs->pAttachments[i].blendEnable) blends |= 1u << i;
					const auto state = uwp_diagnostics::pipeline_state(ia ? static_cast<unsigned>(ia->topology) : 15u,
						ia && ia->primitiveRestartEnable, cs ? cs->attachmentCount : 0u,
						ms ? static_cast<unsigned>(ms->rasterizationSamples) : 0u, blends,
						cs && cs->logicOpEnable, ds && ds->depthTestEnable, ds && ds->stencilTestEnable, ms && ms->alphaToCoverageEnable);
					const auto failure = result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
					if (start >= 0 && failure == VK_ERROR_OUT_OF_HOST_MEMORY && !m_pipeline &&
						!vk::g_render_device->is_lost() && uwp_diagnostics::rejected_guest_strip(start, std::ftell(stderr)))
					{
						// Only the exact guest draw key is unavailable this session.
						// The compiler never publishes this empty wrapper. Preserve
						// first_vk_site for unexpected failures later in the game.
						rsx_log.warning("UWP: Dozen rejected guest strip pixel stage (0x80070057, state 0x%x)", state);
						return *this;
					}
					uwp_diagnostics::pipeline_failure(static_cast<int>(failure), call_line, state);
					vk::die_with_error(failure, "vkCreateGraphicsPipelines");
					return *this;
				}
#else
				CHECK_RESULT(vkCreateGraphicsPipelines(m_device, pipeline_cache, 1, &create_info, nullptr, &m_pipeline));
#endif
			}
			else
			{
				VkComputePipelineCreateInfo create_info = *p_compute_info;
				create_info.layout = m_pipeline_layout;
				CHECK_RESULT(vkCreateComputePipelines(m_device, pipeline_cache, 1, &create_info, nullptr, &m_pipeline));
			}

			// Startup stall timing: slow pipelines and a running total
			{
				static atomic_t<u64> s_count = 0, s_us = 0;
				const u64 us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - pipe_start).count();
				const u64 n = ++s_count, total = s_us += us;
#ifdef RPCS3_UWP
				g_uwp_pipelines_created++;
				if (!uwp_work::predicting_draw) ++uwp_work::pipeline_builds;
#endif

				if (
#ifdef RPCS3_UWP
					!uwp_work::predicting_draw &&
#endif
					(us >= 50'000 || (n & (n - 1)) == 0))
					rsx_log.always()("VK: %s pipeline took %.3fs (%u pipelines, %.3fs total)", is_graphics_pipe ? "graphics" : "compute", us / 1e6, n, total / 1e6);
			}

			m_linked = true;
			return *this;
		}

		bool program::has_uniform(program_input_type type, std::string_view uniform_name)
		{
			for (auto& set : m_sets)
			{
				const auto& uniform = set.m_inputs[type];
				return std::any_of(uniform.cbegin(), uniform.cend(), [&uniform_name](const auto& u)
				{
					return u.name == uniform_name;
				});
			}

			return false;
		}

		std::pair<u32, u32> program::get_uniform_location(::glsl::program_domain domain, program_input_type type, std::string_view uniform_name)
		{
			for (unsigned i = 0; i < ::size32(m_sets); ++i)
			{
				const auto& type_arr = m_sets[i].m_inputs[type];
				const auto result = std::find_if(type_arr.cbegin(), type_arr.cend(), [&](const auto& u)
				{
					return u.domain == domain && u.name == uniform_name;
				});

				if (result != type_arr.end())
				{
					return { i, result->location };
				}
			}

			return { umax, umax };
		}

		void program::bind_uniform(const VkDescriptorImageInfoEx& image_descriptor, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == image_descriptor)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, image_descriptor);
		}

#ifndef RPCS3_UWP
		void program::bind_uniform(const VkDescriptorBufferInfoEx &buffer_descriptor, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == buffer_descriptor)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, buffer_descriptor);
		}
#endif

		void program::bind_uniform(const VkDescriptorBufferViewEx& buffer_view, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == buffer_view)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, buffer_view);
		}

		void program::bind_uniform_array(const std::span<const VkDescriptorImageInfoEx>& image_descriptors, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == image_descriptors)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, image_descriptors);
		}

		void program::create_pipeline_layout()
		{
			ensure(!m_linked);
			ensure(m_pipeline_layout == VK_NULL_HANDLE);

			rsx::simple_array<VkPushConstantRange> push_constants{};
			rsx::simple_array<VkDescriptorSetLayout> set_layouts{};

			for (auto& set : m_sets)
			{
				if (!set.m_device)
				{
					continue;
				}

				set.create_descriptor_set_layout();
				set_layouts.push_back(set.m_descriptor_set_layout);

				for (const auto& input : set.m_inputs[input_type_push_constant])
				{
					const auto& range = input.as_push_constant();
					push_constants.push_back({
						.stageFlags = to_shader_stage_flags(input.domain),
						.offset = range.offset,
						.size = range.size
						});
				}
			}

			VkPipelineLayoutCreateInfo create_info
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
				.flags = 0,
				.setLayoutCount = set_layouts.size(),
				.pSetLayouts = set_layouts.data(),
				.pushConstantRangeCount = push_constants.size(),
				.pPushConstantRanges = push_constants.data()
			};
			CHECK_RESULT(vkCreatePipelineLayout(m_device, &create_info, nullptr, &m_pipeline_layout));
		}

		program& program::bind(const vk::command_buffer& cmd, VkPipelineBindPoint bind_point)
		{
			VkDescriptorSet bind_sets[binding_set_index_max_enum];
			unsigned count = 0;

			for (auto& set : m_sets)
			{
				if (!set.m_device)
				{
					continue;
				}

#ifdef RPCS3_UWP
				// Most dense draws keep at least one table. Take the same
				// clean-handle path here without entering either commit routine.
				// Still bind below so a new recording/layout sees both sets.
				if (!set.m_any_descriptors_dirty && set.m_descriptor_set)
				{
					bind_sets[count++] = set.m_descriptor_set.value();
					continue;
				}
				bind_sets[count++] = set.m_descriptor_set.is_small_table() ? set.commit_draw(cmd) : set.commit();
#else
				bind_sets[count++] = set.commit();   // Commit variable changes and return handle to the new set
#endif
			}

			cmd.bind_pipeline(m_pipeline, bind_point);
			cmd.bind_descriptor_sets({ bind_sets, count }, bind_point, m_pipeline_layout);
			return *this;
		}

		void descriptor_table_t::destroy()
		{
			if (!m_device)
			{
				return;
			}

			if (m_descriptor_set_layout)
			{
				vkDestroyDescriptorSetLayout(m_device, m_descriptor_set_layout, nullptr);
			}

			if (m_descriptor_pool)
			{
				m_descriptor_pool->destroy();
				m_descriptor_pool.reset();
			}

			m_device = VK_NULL_HANDLE;
		}

		void descriptor_table_t::init(VkDevice dev)
		{
			m_device = dev;

			size_t bind_slots_count = 0;
			for (auto& type_arr : m_inputs)
			{
				if (type_arr.empty() || type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				bind_slots_count += type_arr.size();
			}

#ifdef RPCS3_UWP
			m_uwp_immediate_writes.reset();
			m_uwp_tracked = false;
			m_uwp_untracked_images = 0;
			m_uwp_key = {};
			m_uwp_recent = {};
#endif
			m_descriptor_slots.resize(bind_slots_count);
			std::fill(m_descriptor_slots.begin(), m_descriptor_slots.end(), descriptor_slot_t{});

			m_descriptors_dirty.resize(bind_slots_count);
			std::fill(m_descriptors_dirty.begin(), m_descriptors_dirty.end(), false);
		}

		VkDescriptorSet descriptor_table_t::allocate_descriptor_set()
		{
			if (!m_descriptor_pool)
			{
				create_descriptor_pool();
			}

			return m_descriptor_pool->allocate(m_descriptor_set_layout);
		}

		void descriptor_table_t::create_descriptor_template()
		{
			auto push_descriptor_slot = [this](unsigned idx, VkWriteDescriptorSet& writer)
			{
				const auto& slot = m_descriptor_slots[idx];
				const VkDescriptorType type = m_descriptor_types[idx];

				writer.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writer.dstBinding = idx;
				writer.descriptorCount = 1;
				writer.descriptorType = type;

				if (auto ptr = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					m_descriptor_set.push(*ptr, type, idx);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					m_descriptor_set.push(*ptr, type, idx);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					m_descriptor_set.push(ptr->view, type, idx);
					return;
				}

				if (auto ptr = std::get_if<descriptor_image_array_t>(&slot))
				{
					// We need to convert the VkDescriptorImageInfoEx entries back to the native vulkan variants since we're going to be flushing an array with no stride check
					auto vk_data = ptr->map(FN(static_cast<VkDescriptorImageInfo>(x)));

					writer.descriptorCount = ptr->size();
					m_descriptor_set.push(vk_data.data(), vk_data.size(), type, idx);
					return;
				}

				fmt::throw_exception("Unexpected descriptor structure at index %u", idx);
			};

			m_descriptor_template_typemask = 0u;
			m_descriptor_template.clear();

			for (unsigned i = 0; i < m_descriptor_slots.size(); ++i)
			{
				m_descriptor_template_typemask |= (1u << static_cast<u32>(m_descriptor_types[i]));
				VkWriteDescriptorSet _template{};

				push_descriptor_slot(i, _template);
				m_descriptors_dirty[i] = false;
				m_descriptor_template.push_back(_template);
			}

			m_descriptor_template_cache_id = umax;
			ensure(m_descriptor_template.size() == m_descriptor_slots.size());
		}

		void descriptor_table_t::update_descriptor_template()
		{
			auto update_descriptor_slot = [this](unsigned idx)
			{
				const auto& slot = m_descriptor_slots[idx];

				if (auto ptr = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					m_descriptor_template[idx].pImageInfo = m_descriptor_set.store(*ptr);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					m_descriptor_template[idx].pBufferInfo = m_descriptor_set.store(*ptr);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					m_descriptor_template[idx].pTexelBufferView = m_descriptor_set.store(ptr->view);
					return;
				}

				if (auto ptr = std::get_if<descriptor_image_array_t>(&slot))
				{
					auto vk_data = ptr->map(FN(static_cast<VkDescriptorImageInfo>(x))); // This can be optimized to update only changed ids but this is an interpreter-only feature for now
					ensure(m_descriptor_template[idx].descriptorCount == ptr->size());
					m_descriptor_template[idx].pImageInfo = m_descriptor_set.store(vk_data);
					return;
				}

				fmt::throw_exception("Unexpected descriptor structure at index %u", idx);
			};

			{
				std::lock_guard lock(m_descriptor_set);
				const bool cache_is_valid = m_descriptor_template_cache_id == m_descriptor_set.cache_id();

				for (unsigned i = 0; i < m_descriptor_slots.size(); ++i)
				{
					m_descriptor_template[i].dstSet = m_descriptor_set.value();
					if (!m_descriptors_dirty[i] && cache_is_valid)
					{
						continue;
					}

					// Update
					update_descriptor_slot(i);
					m_descriptors_dirty[i] = false;
				}
			}

			// Push
			m_descriptor_set.push(m_descriptor_template, m_descriptor_template_typemask);
			m_descriptor_template_cache_id = m_descriptor_set.cache_id();
		}

#ifdef RPCS3_UWP
		VkDescriptorSet descriptor_table_t::commit_draw(const vk::command_buffer& cmd)
		{
			if (!m_any_descriptors_dirty && m_descriptor_set)
				return m_descriptor_set.value();

			const auto slots = ::size32(m_descriptor_slots);
			const auto read = [this](u32 i, uwp_descriptors::binding& key)
			{
				const auto& slot = m_descriptor_slots[i];
				if (const auto image = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					const bool known = uwp_descriptors::material_key(key, image->resourceId,
						reinterpret_cast<uptr>(image->imageView), reinterpret_cast<uptr>(image->sampler),
						static_cast<u32>(image->imageLayout), image->uwp_view, image->uwp_sampler);
					// Layout and binding types are fixed. Dirty slots alone
					// can change whether this set has complete identities.
					if (known) m_uwp_untracked_images &= ~(1u << i);
					else m_uwp_untracked_images |= 1u << i;
				}
				else if (const auto buffer = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					key = { buffer->resourceId, reinterpret_cast<uptr>(buffer->buffer), buffer->offset, buffer->range };
				}
				else if (const auto view = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					key = { view->resourceId, reinterpret_cast<uptr>(view->view), 0, 0 };
				}
				else
				{
					return false;
				}
				return true;
			};

			if (!m_uwp_key.refresh(slots, read)) return commit();
			const auto key = m_uwp_key.data();
			const auto tag = m_uwp_key.tag();
			const bool share = uwp_descriptors::reusable_resources(m_uwp_tracked && !m_uwp_untracked_images,
				m_descriptor_set.writes_immediately(), key);
			uwp_descriptors::recorded.fetch_add(1, std::memory_order_relaxed);
			if (m_descriptor_pool)
			{
				if (auto hit = m_uwp_recent.find(cmd.uwp_recording_id, m_descriptor_pool->uwp_generation, key, tag, share))
				{
					// Rebind the immutable set. Do not clear per-slot dirtiness here:
					// the next miss must refresh the last written descriptor template.
					m_descriptor_set.adopt_draw_set(hit);
					m_any_descriptors_dirty = false;
					uwp_descriptors::reused.fetch_add(1, std::memory_order_relaxed);
					return hit;
				}
			}

			VkDescriptorSet set;
			if (m_descriptor_set.writes_immediately())
			{
				// Key refresh above excludes arrays. This is a fresh set,
				// never an update to a set referenced by a previous draw.
				// The layout and slot vector stay fixed between commits.
				// Do not share these pointers with the deferred writer.
				set = allocate_descriptor_set();
				const auto writes = m_uwp_immediate_writes.prepare(slots, set, [this](u32 i, VkWriteDescriptorSet& write)
				{
					write = {
						.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
						.dstBinding = i,
						.descriptorCount = 1,
						.descriptorType = m_descriptor_types[i],
					};
					const auto& slot = m_descriptor_slots[i];
					if (const auto image = std::get_if<VkDescriptorImageInfoEx>(&slot))
						write.pImageInfo = image;
					else if (const auto buffer = std::get_if<VkDescriptorBufferInfoEx>(&slot))
						write.pBufferInfo = buffer;
					else
						write.pTexelBufferView = &std::get<VkDescriptorBufferViewEx>(slot).view;
				});
				vkUpdateDescriptorSets(m_device, slots, writes, 0, nullptr);
				m_descriptor_set.adopt_draw_set(set);
				m_any_descriptors_dirty = false;
			}
			else
			{
				set = commit();
			}
			// Allocation can switch the active pool or flush the command buffer.
			m_uwp_recent.remember(cmd.uwp_recording_id, m_descriptor_pool->uwp_generation, key, set, tag, share);
			return set;
		}
#endif

		VkDescriptorSet descriptor_table_t::commit()
		{
			if (!m_descriptor_set)
			{
				m_any_descriptors_dirty = true;
				std::fill(m_descriptors_dirty.begin(), m_descriptors_dirty.end(), false);
			}

			// Check if we need to actually open a new set
			if (!m_any_descriptors_dirty)
			{
				return m_descriptor_set.value();
			}

			m_descriptor_set = allocate_descriptor_set();

			if (!m_descriptor_template.empty()) [[ likely ]]
			{
				// Run pointer updates. Optimized for cached back-to-back updates which are quite frequent.
				update_descriptor_template();
			}
			else
			{
				// Creating the template also seeds initial values
				create_descriptor_template();
			}

			m_descriptor_set.on_bind();
			m_any_descriptors_dirty = false;

			return m_descriptor_set.value();
		}

		void descriptor_table_t::create_descriptor_set_layout()
		{
			ensure(m_descriptor_set_layout == VK_NULL_HANDLE);

			rsx::simple_array<VkDescriptorSetLayoutBinding> bindings;
			bindings.reserve(16);

			m_descriptor_pool_sizes.clear();
			m_descriptor_pool_sizes.reserve(input_type_max_enum);

			std::unordered_map<u32, VkDescriptorType> descriptor_type_map;

			auto descriptor_count = [](std::string_view name) -> u32
			{
				const auto start = name.find_last_of("[");
				if (start == std::string::npos)
				{
					return 1;
				}

				const auto end = name.find_last_of("]");
				ensure(end != std::string::npos && start < end, "Invalid variable name");

				const std::string_view array_size = name.substr(start + 1, end - start - 1);
				if (const auto count = std::atoi(array_size.data());
					count > 0)
				{
					return count;
				}

				return 1;
			};

			for (const auto& type_arr : m_inputs)
			{
				if (type_arr.empty() || type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				VkDescriptorType type = to_descriptor_type(type_arr.front().type);
				m_descriptor_pool_sizes.push_back({ .type = type });

				for (const auto& input : type_arr)
				{
					VkDescriptorSetLayoutBinding binding
					{
						.binding = input.location,
						.descriptorType = type,
						.descriptorCount = descriptor_count(input.name),
						.stageFlags = to_shader_stage_flags(input.domain) | input.ex_stages
					};
					bindings.push_back(binding);

					descriptor_type_map[input.location] = type;
					m_descriptor_pool_sizes.back().descriptorCount += binding.descriptorCount;
				}
			}

			m_descriptor_types.resize(::size32(m_descriptors_dirty));

			for (u32 i = 0; i < ::size32(m_descriptors_dirty); ++i)
			{
				if (descriptor_type_map.find(i) == descriptor_type_map.end())
				{
					fmt::throw_exception("Invalid input structure. Some input bindings were not declared!");
				}
				m_descriptor_types[i] = descriptor_type_map[i];
			}

			m_descriptor_set_layout = vk::descriptors::create_layout(bindings);
		}

		void descriptor_table_t::create_descriptor_pool()
		{
			m_descriptor_pool = std::make_unique<descriptor_pool>();
			#ifdef RPCS3_UWP
			// Test switch for the Xbox memory budget: LocalState/desc_pool_max (see uwp_main.cpp).
			m_descriptor_pool->create(*vk::g_render_device, m_descriptor_pool_sizes, 16u, g_uwp_desc_pool_max);
#else
			m_descriptor_pool->create(*vk::g_render_device, m_descriptor_pool_sizes, 16u, 4096u);
#endif
		}

		void descriptor_table_t::validate() const
		{
			// Check for overlapping locations
			std::set<u32> taken_locations;

			for (auto& type_arr : m_inputs)
			{
				if (type_arr.empty() ||
					type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				for (const auto& input : type_arr)
				{
					ensure(taken_locations.find(input.location) == taken_locations.end(), "Overlapping input locations found.");
					taken_locations.insert(input.location);
				}
			}
		}
	}
}
