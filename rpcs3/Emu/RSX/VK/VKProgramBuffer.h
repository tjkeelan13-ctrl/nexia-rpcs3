#pragma once
#include "VKVertexProgram.h"
#include "VKFragmentProgram.h"
#include "VKPipelineCompiler.h"
#include "../Program/ProgramStateCache.h"

#ifdef RPCS3_UWP
#include "uwp/app/uwp_pipeline_store.h"
extern bool g_uwp_deferred_shader_compile; // VKProgramPipeline.cpp
#endif

namespace vk
{
	struct VKTraits
	{
		using vertex_program_type = VKVertexProgram;
		using fragment_program_type = VKFragmentProgram;
		using pipeline_type = vk::glsl::program;
		using pipeline_storage_type = std::unique_ptr<vk::glsl::program>;
		using pipeline_properties = vk::pipeline_props;

		static
			void recompile_fragment_program(const RSXFragmentProgram& RSXFP, fragment_program_type& fragmentProgramData, usz ID)
		{
			fragmentProgramData.Decompile(RSXFP);
			fragmentProgramData.id = static_cast<u32>(ID);
#ifdef RPCS3_UWP
			if (g_uwp_deferred_shader_compile)
				return; // compiled by build_pipeline's compiler thread
#endif
			fragmentProgramData.Compile();
		}

		static
			void recompile_vertex_program(const RSXVertexProgram& RSXVP, vertex_program_type& vertexProgramData, usz ID)
		{
			vertexProgramData.Decompile(RSXVP);
			vertexProgramData.id = static_cast<u32>(ID);
#ifdef RPCS3_UWP
			if (g_uwp_deferred_shader_compile)
				return;
#endif
			vertexProgramData.Compile();
		}

		static
			void validate_pipeline_properties(const VKVertexProgram&, const VKFragmentProgram& fp, vk::pipeline_props& properties)
		{
#ifdef RPCS3_UWP
			static_assert(VK_BLEND_OP_ADD == 0 && VK_BLEND_OP_MAX == 4 && VK_BLEND_FACTOR_ZERO == 0 &&
				(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT) == 7 &&
				VK_COLOR_COMPONENT_A_BIT == 8);
			static_assert(VK_IMAGE_LAYOUT_GENERAL == 1 && VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL == 2 &&
				VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL == 3);
			properties.renderpass_key = uwp_shader::compatible_pass(properties.renderpass_key, properties.state.cs.attachmentCount);
#endif
			//Explicitly disable writing to undefined registers
			properties.state.att_state[0].colorWriteMask &= fp.output_color_masks[0];
			properties.state.att_state[1].colorWriteMask &= fp.output_color_masks[1];
			properties.state.att_state[2].colorWriteMask &= fp.output_color_masks[2];
			properties.state.att_state[3].colorWriteMask &= fp.output_color_masks[3];
#ifdef RPCS3_UWP
			uwp_shader::match_attachments(properties.state, properties.renderpass_key, VK_FORMAT_D16_UNORM, VK_FORMAT_D32_SFLOAT);
#endif
		}

		static
			pipeline_type* build_pipeline(
				const vertex_program_type& vertexProgramData,
				const fragment_program_type& fragmentProgramData,
				const vk::pipeline_props& pipelineProperties,
				bool compile_async,
				std::function<pipeline_type*(pipeline_storage_type&)> callback
#ifdef RPCS3_UWP
				, uwp_work::demand misses, uwp_rsx::pipeline_burst* burst = nullptr
#endif
			)
		{
			vk::pipe_compiler::op_flags compiler_flags = compile_async ? vk::pipe_compiler::COMPILE_DEFERRED : vk::pipe_compiler::COMPILE_INLINE;
			compiler_flags |= vk::pipe_compiler::SEPARATE_SHADER_OBJECTS;

			if (vertexProgramData.Flags() & RSX_SHADER_CONTROL_FLAT_SHADING)
			{
				compiler_flags |= vk::pipe_compiler::USE_LAST_PROVOKING_VERTEX;
			}

#ifdef RPCS3_UWP
			auto compiler = vk::get_pipe_compiler(compile_async ? burst : nullptr);
			// The async job owns a copy of both shader programs. Transfer that
			// ownership exactly once. Inline jobs finish on the calling thread.
			vk::pipe_compiler::callback_t queued;
			if (compile_async) queued = std::move(callback);
			if (!vertexProgramData.handle || !fragmentProgramData.handle ||
				pipelineProperties.state.ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
			{
				// Supply both immutable module identities for strips, even when the
				// program cache already owns compiled handles. compile_once reuses them.
				auto result = compiler->compile(
					pipelineProperties,
					&const_cast<vertex_program_type&>(vertexProgramData).shader,
					&const_cast<fragment_program_type&>(fragmentProgramData).shader,
					compiler_flags, std::move(queued),
					vertexProgramData.uniforms,
					fragmentProgramData.uniforms, std::move(misses));

				return compile_async ? nullptr : callback(result);
			}
#else
			auto compiler = vk::get_pipe_compiler();
#endif
			auto result = compiler->compile(
				pipelineProperties,
				vertexProgramData.handle,
				fragmentProgramData.handle,
				compiler_flags,
#ifdef RPCS3_UWP
				std::move(queued),
#else
				callback,
#endif
				vertexProgramData.uniforms,
				fragmentProgramData.uniforms
#ifdef RPCS3_UWP
				, std::move(misses)
#endif
			);

#ifdef RPCS3_UWP
			if (compile_async) return nullptr;
#endif
			return callback(result);
		}
	};

	struct program_cache : public program_state_cache<VKTraits>
	{
		program_cache(decompiler_callback_t callback)
		{
			notify_pipeline_compiled = callback;
		}

		u64 get_hash(const vk::pipeline_props& props)
		{
			return rpcs3::hash_struct<vk::pipeline_props>(props);
		}

		u64 get_hash(const RSXVertexProgram& prog)
		{
			return program_hash_util::vertex_program_utils::get_vertex_program_ucode_hash(prog);
		}

		u64 get_hash(const RSXFragmentProgram& prog)
		{
			return program_hash_util::fragment_program_utils::get_fragment_program_ucode_hash(prog);
		}

		template <typename... Args>
		void add_pipeline_entry(RSXVertexProgram& vp, RSXFragmentProgram& fp, vk::pipeline_props& props, Args&& ...args)
		{
			get_graphics_pipeline(nullptr, vp, fp, props, false, false,
#ifdef RPCS3_UWP
				false, // Preloading has no current HUD draw.
#endif
				std::forward<Args>(args)...);
		}

		void preload_programs(rsx::program_cache_hint_t* cache_hint, const RSXVertexProgram& vp, const RSXFragmentProgram& fp)
		{
			search_vertex_program(cache_hint, vp);
			search_fragment_program(cache_hint, fp);
		}

#ifdef RPCS3_UWP
		// During the parallel read pass another thread can still be
		// assigning a program's numeric ID. Only take its stable address.
		uwp_shader::link_schedule::key preload_stages(const RSXVertexProgram& vp, const RSXFragmentProgram& fp)
		{
			const auto& vertex = std::get<0>(search_vertex_program(nullptr, vp));
			const auto& fragment = std::get<0>(search_fragment_program(nullptr, fp));
			return {reinterpret_cast<std::uintptr_t>(&vertex), reinterpret_cast<std::uintptr_t>(&fragment)};
		}

		static bool prepare_preload(pipeline_props& props)
		{
			uwp_shader::match_attachments(props.state, props.renderpass_key, VK_FORMAT_D16_UNORM, VK_FORMAT_D32_SFLOAT);
			return uwp_shader::prepare_assembly(props.state.ia, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
				VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		}
#endif

		bool check_cache_missed() const
		{
			return m_cache_miss_flag;
		}
	};
}
