#pragma once
#ifdef RPCS3_UWP
#include "uwp/app/uwp_compile_work.h"
namespace uwp_rsx { struct pipeline_burst; }
#endif
#include "Utilities/lockless.h"
#include "VKProgramPipeline.h"
#include "vkutils/graphics_pipeline_state.hpp"
#include "util/fnv_hash.hpp"
#include <utility>

namespace vk
{
	class render_device;

	struct pipeline_props
	{
		graphics_pipeline_state state;
		u64 renderpass_key;

		bool operator==(const pipeline_props& other) const
		{
			if (renderpass_key != other.renderpass_key)
				return false;

			if (memcmp(&state.ia, &other.state.ia, sizeof(VkPipelineInputAssemblyStateCreateInfo)))
				return false;

			if (memcmp(&state.rs, &other.state.rs, sizeof(VkPipelineRasterizationStateCreateInfo)))
				return false;

			// Cannot memcmp cs due to pAttachments being a pointer to memory
			if (state.cs.attachmentCount != other.state.cs.attachmentCount ||
				state.cs.logicOp != other.state.cs.logicOp ||
				state.cs.logicOpEnable != other.state.cs.logicOpEnable ||
				memcmp(state.cs.blendConstants, other.state.cs.blendConstants, 4 * sizeof(f32)))
				return false;

			if (memcmp(state.att_state, &other.state.att_state, state.cs.attachmentCount * sizeof(VkPipelineColorBlendAttachmentState)))
				return false;

			if (memcmp(&state.ds, &other.state.ds, sizeof(VkPipelineDepthStencilStateCreateInfo)))
				return false;

#ifndef RPCS3_UWP
			if (state.ms.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT)
#endif
			// The Xbox lookup hash no longer reads multisample state.
			// Always distinguish its full state and mask in the comparator.
			{
				if (memcmp(&state.ms, &other.state.ms, sizeof(VkPipelineMultisampleStateCreateInfo)))
					return false;

				if (state.temp_storage.msaa_sample_mask != other.state.temp_storage.msaa_sample_mask)
					return false;
			}

			return true;
		}
	};

	class pipe_compiler
	{
	public:
		enum op_flag_bits
		{
			COMPILE_DEFAULT = 0,
			COMPILE_INLINE = 1,
			COMPILE_DEFERRED = 2,
			SEPARATE_SHADER_OBJECTS = 4,
			USE_LAST_PROVOKING_VERTEX = 8
		};

		using op_flags = rsx::flags32_t;

		using callback_t = std::function<void(std::unique_ptr<glsl::program>&)>;
		using graphics_pipe_create_callback_t = std::function<VkGraphicsPipelineCreateInfo()>;

		pipe_compiler();
		~pipe_compiler();

		void initialize(const vk::render_device* pdev, VkPipelineCache pipe_cache);

		std::unique_ptr<glsl::program> compile(
			const VkComputePipelineCreateInfo& cs,
			op_flags flags, callback_t callback = {},
			const std::vector<glsl::program_input>& cs_inputs = {});

		std::unique_ptr<glsl::program> compile(
			const VkGraphicsPipelineCreateInfo& create_info,
			op_flags flags, callback_t callback = {},
			const std::vector<glsl::program_input>& vs_inputs = {},
			const std::vector<glsl::program_input>& fs_inputs = {});

		std::unique_ptr<glsl::program> compile(
			const vk::pipeline_props &create_info,
			VkShaderModule vs,
			VkShaderModule fs,
			op_flags flags, callback_t callback = {},
			const std::vector<glsl::program_input>& vs_inputs = {},
			const std::vector<glsl::program_input>& fs_inputs = {}
#ifdef RPCS3_UWP
			, uwp_work::demand misses = {}
#endif
		);

#ifdef RPCS3_UWP
		// Like the VkShaderModule overload, for shaders whose SPIR-V compile was deferred: the
		// modules are compiled (once, shader::compile_once) on the thread that builds the pipeline.
		std::unique_ptr<glsl::program> compile(
			const vk::pipeline_props &create_info,
			glsl::shader* vs,
			glsl::shader* fs,
			op_flags flags, callback_t callback,
			const std::vector<glsl::program_input>& vs_inputs,
			const std::vector<glsl::program_input>& fs_inputs,
			uwp_work::demand misses = {});
#endif

		std::unique_ptr<glsl::program> compile(
			graphics_pipe_create_callback_t get_create_info,
			op_flags flags, callback_t callback,
			const std::vector<glsl::program_input>& vs_inputs,
			const std::vector<glsl::program_input>& fs_inputs);

		void operator()();
#ifdef RPCS3_UWP
		void set_worker_index(unsigned i) { m_worker_index.store(i, std::memory_order_release); }
		static void clear_draw_queue();
#endif

	private:
		class compute_pipeline_props : public VkComputePipelineCreateInfo
		{
			// Storage for the entry name
			std::string entry_name;

		public:
			compute_pipeline_props() = default;
			compute_pipeline_props(const VkComputePipelineCreateInfo& info)
			{
				(*static_cast<VkComputePipelineCreateInfo*>(this)) = info;
				entry_name = info.stage.pName;
				stage.pName = entry_name.c_str();
			}
		};

		struct pipe_compiler_job
		{
			bool is_graphics_job;
			callback_t callback_func;
			graphics_pipe_create_callback_t create_info_func;

			vk::pipeline_props graphics_data;
			compute_pipeline_props compute_data;
			VkShaderModule graphics_modules[2];
#ifdef RPCS3_UWP
			struct draw_token {};
			bool queued_draw = false;
			explicit pipe_compiler_job(draw_token) : is_graphics_job(true), graphics_modules{}, queued_draw(true) {}
			glsl::shader* deferred_shaders[2] = {};
			static inline VkShaderModule s_no_modules[2] = {};
			// The queue only consults these hints on automatic gameplay draws.
			bool uwp_inflight_shader() const
			{
				return uwp_work::draw_pairs.candidate_busy(uwp_work::shader_pairs::signature(deferred_shaders[0], deferred_shaders[1]));
			}

			void uwp_claim_shader(unsigned lane) const
			{
				uwp_work::draw_pairs.claim(lane, uwp_work::shader_pairs::signature(deferred_shaders[0], deferred_shaders[1]));
			}
#endif
			std::vector<glsl::program_input> inputs;

			op_flags flags;

			pipe_compiler_job(
				const vk::pipeline_props& props,
				VkShaderModule modules[2],
				const std::vector<glsl::program_input>& vs_in,
				const std::vector<glsl::program_input>& fs_in,
				op_flags flags_,
				callback_t func)
			{
				callback_func = std::move(func);
				graphics_data = props;
				graphics_modules[0] = modules[0];
				graphics_modules[1] = modules[1];
				is_graphics_job = true;
				flags = flags_;

				inputs.reserve(vs_in.size() + fs_in.size());
				inputs.insert(inputs.end(), vs_in.begin(), vs_in.end());
				inputs.insert(inputs.end(), fs_in.begin(), fs_in.end());
			}

#ifdef RPCS3_UWP
			pipe_compiler_job(
				const vk::pipeline_props& props,
				glsl::shader* shaders[2],
				const std::vector<glsl::program_input>& vs_in,
				const std::vector<glsl::program_input>& fs_in,
				op_flags flags_,
				callback_t func)
				: pipe_compiler_job(props, s_no_modules, vs_in, fs_in, flags_, std::move(func))
			{
				deferred_shaders[0] = shaders[0];
				deferred_shaders[1] = shaders[1];
			}
#endif

			pipe_compiler_job(
				graphics_pipe_create_callback_t pipe_info_create_fn,
				const std::vector<glsl::program_input>& vs_in,
				const std::vector<glsl::program_input>& fs_in,
				op_flags flags_,
				callback_t func)
			{
				callback_func = std::move(func);
				create_info_func = std::move(pipe_info_create_fn);
				is_graphics_job = true;
				flags = flags_;

				graphics_modules[0] = VK_NULL_HANDLE;
				graphics_modules[1] = VK_NULL_HANDLE;

				inputs.reserve(vs_in.size() + fs_in.size());
				inputs.insert(inputs.end(), vs_in.begin(), vs_in.end());
				inputs.insert(inputs.end(), fs_in.begin(), fs_in.end());
			}

			pipe_compiler_job(
				const VkComputePipelineCreateInfo& props,
				const std::vector<glsl::program_input>& cs_in,
				op_flags flags_,
				callback_t func)
			{
				callback_func = std::move(func);
				compute_data = props;
				is_graphics_job = false;
				flags = flags_;

				graphics_modules[0] = VK_NULL_HANDLE;
				graphics_modules[1] = VK_NULL_HANDLE;

				inputs = cs_in;
			}
		};

		const vk::render_device* m_device = nullptr;
		lf_queue<pipe_compiler_job> m_work_queue;
#ifdef RPCS3_UWP
		static uwp_work::draw_queue<pipe_compiler_job> s_draws;
		uwp_work::pipeline_load m_load;
		std::atomic<unsigned> m_worker_index{~0u};
		friend pipe_compiler* get_pipe_compiler(uwp_rsx::pipeline_burst*);
		friend bool can_predict_draw();
#endif
		VkPipelineCache m_pipeline_cache = VK_NULL_HANDLE;

		std::unique_ptr<glsl::program> int_compile_compute_pipe(
			const VkComputePipelineCreateInfo& create_info,
			const std::vector<glsl::program_input>& cs_inputs,
			op_flags flags);

		std::unique_ptr<glsl::program> int_compile_graphics_pipe(
			const VkGraphicsPipelineCreateInfo& create_info,
			const std::vector<glsl::program_input>& vs_inputs,
			const std::vector<glsl::program_input>& fs_inputs,
			op_flags flags);

		std::unique_ptr<glsl::program> int_compile_graphics_pipe(
			const vk::pipeline_props &create_info,
			VkShaderModule modules[2],
			const std::vector<glsl::program_input>& vs_inputs,
			const std::vector<glsl::program_input>& fs_inputs,
			op_flags flags
#ifdef RPCS3_UWP
			, const glsl::shader* vertex = nullptr, const glsl::shader* fragment = nullptr
#endif
		);

		std::unique_ptr<glsl::program> int_compile_graphics_pipe(
			graphics_pipe_create_callback_t pipe_info_create_fn,
			const std::vector<glsl::program_input>& vs_inputs,
			const std::vector<glsl::program_input>& fs_inputs,
			op_flags flags);
	};

	void initialize_pipe_compiler(int num_worker_threads = 0, VkPipelineCache pipe_cache = VK_NULL_HANDLE);
	void resize_pipe_compiler(int num_worker_threads = 0);
	void destroy_pipe_compiler();
#ifdef RPCS3_UWP
	// RSX thread only. The worker rechecks load and memory before starting.
	bool can_predict_draw();
	pipe_compiler* get_pipe_compiler(uwp_rsx::pipeline_burst* burst = nullptr);
#else
	pipe_compiler* get_pipe_compiler();
#endif
}

#ifdef RPCS3_UWP
extern bool g_uwp_static_pipeline_state; // VKPipelineCompiler.cpp
extern std::string g_uwp_pipeline_cache_path; // VKPipelineCompiler.cpp
extern bool g_uwp_pso_library; // VKPipelineCompiler.cpp
#endif

namespace rpcs3
{
	template <>
	inline usz hash_struct<vk::pipeline_props>(const vk::pipeline_props& pipelineProperties)
	{
#ifdef RPCS3_UWP
		// The disk cache uses this hash in the filename. XOR would lose the
		// order of render targets and cancel two identical attachments.
		auto state = pipelineProperties.state;
		state.ia.pNext = state.ds.pNext = state.rs.pNext = state.ms.pNext = nullptr;
		state.ms.pSampleMask = nullptr;
		usz seed = hash64(fnv_seed, pipelineProperties.renderpass_key);
		seed = hash64(seed, hash_struct(state.ia));
		seed = hash64(seed, hash_struct(state.ds));
		seed = hash64(seed, hash_struct(state.rs));
		seed = hash64(seed, hash_struct(state.ms));
		seed = hash64(seed, state.temp_storage.msaa_sample_mask);
		seed = hash64(seed, state.cs.attachmentCount);
		seed = hash64(seed, state.cs.logicOpEnable);
		seed = hash64(seed, static_cast<u32>(state.cs.logicOp));
		for (const auto& value : state.cs.blendConstants)
		{
			seed = hash64(seed, hash_struct(value));
		}
		for (usz i = 0; i < state.cs.attachmentCount; ++i)
		{
			seed = hash64(seed, hash_struct(state.att_state[i]));
		}
		return seed;
#else
		usz seed = hash_base(pipelineProperties.renderpass_key);
		seed ^= hash_struct(pipelineProperties.state.ia);
		seed ^= hash_struct(pipelineProperties.state.ds);
		seed ^= hash_struct(pipelineProperties.state.rs);
		seed ^= hash_struct(pipelineProperties.state.ms);
		seed ^= hash_base(pipelineProperties.state.temp_storage.msaa_sample_mask);

		// Do not compare pointers to memory!
		VkPipelineColorBlendStateCreateInfo tmp;
		memcpy(&tmp, &pipelineProperties.state.cs, sizeof(VkPipelineColorBlendStateCreateInfo));
		tmp.pAttachments = nullptr;

		for (usz i = 0; i < pipelineProperties.state.cs.attachmentCount; ++i)
		{
			seed ^= hash_struct(pipelineProperties.state.att_state[i]);
		}
		return hash_base(seed);
#endif
	}
}
