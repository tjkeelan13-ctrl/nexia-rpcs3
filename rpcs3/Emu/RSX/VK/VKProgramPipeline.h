#pragma once

#include "VulkanAPI.h"
#include "Emu/RSX/Program/GLSLTypes.h"

#include "vkutils/descriptors.h"
#include "vkutils/ex.h"

#include <atomic>
#ifdef RPCS3_UWP
#include "uwp/app/uwp_pipeline_store.h"
#endif
#include <memory>
#include <string>
#include <vector>
#include <variant>

namespace vk
{
	namespace glsl
	{
		enum program_input_type : u32
		{
			input_type_uniform_buffer = 0,
			input_type_texel_buffer,
			input_type_texture,
			input_type_storage_buffer,
			input_type_storage_texture,
			input_type_push_constant,
			input_type_attachment,

			// Meta
			input_type_max_enum,
			input_type_undefined = 0xffff'ffff
		};

		struct bound_sampler
		{
			VkFormat format = VK_FORMAT_UNDEFINED;
			VkImage image = VK_NULL_HANDLE;
			VkComponentMapping mapping{};
		};

		struct bound_buffer
		{
			VkFormat format = VK_FORMAT_UNDEFINED;
			VkBuffer buffer = nullptr;
			u64 offset = 0;
			u64 size = 0;
		};

		struct push_constant_ref
		{
			u32 offset = 0;
			u32 size = 0;
		};

		struct program_input
		{
			::glsl::program_domain domain = ::glsl::glsl_invalid_program;
			program_input_type type = input_type_undefined;

			using bound_data_t = std::variant<bound_buffer, bound_sampler, push_constant_ref>;
			bound_data_t bound_data;

			u32 set = 0;
			u32 location = umax;
			std::string name = "undefined";

			VkFlags ex_stages = 0;

			inline bound_buffer& as_buffer() { return *std::get_if<bound_buffer>(&bound_data); }
			inline bound_sampler& as_sampler() { return *std::get_if<bound_sampler>(&bound_data); }
			inline push_constant_ref& as_push_constant() { return *std::get_if<push_constant_ref>(&bound_data); }

			inline const bound_buffer& as_buffer() const { return *std::get_if<bound_buffer>(&bound_data); }
			inline const bound_sampler& as_sampler() const { return *std::get_if<bound_sampler>(&bound_data); }
			inline const push_constant_ref& as_push_constant() const { return *std::get_if<push_constant_ref>(&bound_data); }

			static program_input make(
				::glsl::program_domain domain,
				const std::string& name,
				program_input_type type,
				u32 set,
				u32 location,
				const bound_data_t& data = bound_buffer{})
			{
				return program_input
				{
					.domain = domain,
					.type = type,
					.bound_data = data,
					.set = set,
					.location = location,
					.name = name
				};
			}

			static program_input make(
				::glsl::program_domain domain,
				std::string&& name,
				program_input_type type,
				u32 set,
				u32 location,
				const bound_data_t& data = bound_buffer{})
			{
				return program_input
				{
					.domain = domain,
					.type = type,
					.bound_data = data,
					.set = set,
					.location = location,
					.name = std::move(name)
				};
			}
		};

		class shader
		{
			::glsl::program_domain type = ::glsl::program_domain::glsl_vertex_program;
			VkShaderModule m_handle = VK_NULL_HANDLE;
			std::string m_source;
			std::vector<u32> m_compiled;
#ifdef RPCS3_UWP
			std::shared_ptr<const std::vector<u32>> m_cached_words;
			uwp_shader::stage_id m_stage_id{};
			bool m_stage_identified = false;
			VkShaderModule compile_module(bool deferred);
#endif

		public:
			shader() = default;
			~shader() = default;

			void create(::glsl::program_domain domain, const std::string& source);

			VkShaderModule compile();
#ifdef RPCS3_UWP
			// compile() once, from any thread (a pipeline compiler thread for deferred shaders).
			VkShaderModule compile_once();
			const uwp_shader::stage_id* stage_identity() const
			{
				return m_stage_identified ? &m_stage_id : nullptr;
			}
			// False means the lock was busy. A failed compile still counts as an attempt.
			bool try_compile_once(VkShaderModule& module);
#endif

			void destroy();

			const std::string& get_source() const;
			const std::vector<u32> get_compiled() const;

			VkShaderModule get_handle() const;
		};

		using descriptor_image_array_t = rsx::simple_array<VkDescriptorImageInfoEx>;
		using descriptor_slot_t = std::variant<
			VkDescriptorImageInfoEx,
			VkDescriptorBufferInfoEx,
			VkDescriptorBufferViewEx,
			descriptor_image_array_t>;

		struct descriptor_table_t
		{
			VkDevice m_device = VK_NULL_HANDLE;
			std::array<std::vector<program_input>, input_type_max_enum> m_inputs;

			std::unique_ptr<vk::descriptor_pool> m_descriptor_pool;
			VkDescriptorSetLayout m_descriptor_set_layout = VK_NULL_HANDLE;
			vk::descriptor_set m_descriptor_set{};
			rsx::simple_array<VkDescriptorPoolSize> m_descriptor_pool_sizes;
			rsx::simple_array<VkDescriptorType> m_descriptor_types;

			u32 m_descriptor_template_typemask = 0u;
			rsx::simple_array<VkWriteDescriptorSet> m_descriptor_template;
			u64 m_descriptor_template_cache_id = umax;

			std::vector<descriptor_slot_t> m_descriptor_slots;
			std::vector<bool> m_descriptors_dirty;
			bool m_any_descriptors_dirty = false;

			void init(VkDevice dev);
			void destroy();

			void validate() const;

			void create_descriptor_set_layout();
			void create_descriptor_pool();
			void create_descriptor_template();
			void update_descriptor_template();

			VkDescriptorSet allocate_descriptor_set();
			VkDescriptorSet commit();
#ifdef RPCS3_UWP
			bool m_uwp_tracked = false;
			u32 m_uwp_untracked_images = 0;
			uwp_descriptors::draw_key m_uwp_key;
			uwp_descriptors::recent_sets<VkDescriptorSet> m_uwp_recent;
			uwp_descriptors::immediate_writes<VkWriteDescriptorSet> m_uwp_immediate_writes;
			VkDescriptorSet commit_draw(const vk::command_buffer& cmd);
#endif

			template <typename T>
			inline void notify_descriptor_slot_updated(u32 slot, const T& data)
			{
#ifdef RPCS3_UWP
				m_uwp_key.changed(slot);
				m_uwp_immediate_writes.assign(m_descriptor_slots[slot], data);
#else
				m_descriptor_slots[slot] = data;
#endif
				m_descriptors_dirty[slot] = true;
				m_any_descriptors_dirty = true;
			}
		};

		enum binding_set_index : u32
		{
			// For separate shader objects
			binding_set_index_vertex = 0,
			binding_set_index_fragment = 1,

			// Aliases
			binding_set_index_compute = 0,
			binding_set_index_unified = 0,

			// Meta
			binding_set_index_max_enum = 2,
		};

		class program
		{
		public:
#ifdef RPCS3_UWP
			// Last lookup time (us), for evicting programs that have not been used for a while (Xbox memory budget).
			std::atomic<u64> uwp_last_use{};
			u64 uwp_hint{}; // Immutable after publication. Never a key for drawing.
			u64 uwp_driver_us{}; // Duration of this program's graphics pipeline call.
			bool uwp_observed{}, uwp_predicted{}, uwp_returned{}; // RSX producer only after publication.
#endif
		private:
			VkDevice m_device = VK_NULL_HANDLE;
			VkPipeline m_pipeline = VK_NULL_HANDLE;
			VkPipelineLayout m_pipeline_layout = VK_NULL_HANDLE;

			std::variant<VkGraphicsPipelineCreateInfo, VkComputePipelineCreateInfo> m_info;
			std::array<descriptor_table_t, binding_set_index_max_enum> m_sets;
			bool m_linked = false;

			void init();
			void create_pipeline_layout();

			program& load_uniforms(const std::vector<program_input>& inputs);

		public:

			program(VkDevice dev, const VkGraphicsPipelineCreateInfo& create_info, const std::vector<program_input> &vertex_inputs, const std::vector<program_input>& fragment_inputs);
			program(VkDevice dev, const VkComputePipelineCreateInfo& create_info, const std::vector<program_input>& compute_inputs);
			program(const program&) = delete;
			program(program&& other) = delete;
			~program();

			program& link(VkPipelineCache pipeline_cache, bool separate_stages, bool guest_strip = false);
			program& bind(const vk::command_buffer& cmd, VkPipelineBindPoint bind_point);

			bool has_uniform(program_input_type type, std::string_view uniform_name);
			std::pair<u32, u32> get_uniform_location(::glsl::program_domain domain, program_input_type type, std::string_view uniform_name);

			void bind_uniform(const VkDescriptorImageInfoEx& image_descriptor, u32 set_id, u32 binding_point);
#ifdef RPCS3_UWP
			bool reuse_draw(const vk::command_buffer& cmd) const
			{
				return cmd.reuse_graphics_draw(m_pipeline, m_pipeline_layout,
					m_sets[binding_set_index_vertex], m_sets[binding_set_index_fragment]);
			}
			void bind_draw_image(const auto& view, const auto& sampler, u32 set_id, u32 binding_point)
			{
				uwp_descriptors::bind_image<VkDescriptorImageInfoEx>(m_sets[set_id], binding_point, view, sampler);
			}
			void bind_draw_view(const auto& view, u32 binding_point)
			{
				uwp_descriptors::bind_view<VkDescriptorBufferViewEx>(m_sets[binding_set_index_vertex], binding_point, view);
			}
			void bind_uniform(const VkDescriptorBufferInfoEx& buffer_descriptor, u32 set_id, u32 binding_point)
			{
				uwp_descriptors::bind_buffer(m_sets[set_id], binding_point, buffer_descriptor);
			}
#else
			void bind_uniform(const VkDescriptorBufferInfoEx& buffer_descriptor, u32 set_id, u32 binding_point);
#endif
			void bind_uniform(const VkDescriptorBufferViewEx& buffer_view, u32 set_id, u32 binding_point);

			void bind_uniform_array(const std::span<const VkDescriptorImageInfoEx>& image_descriptors,u32 set_id, u32 binding_point);

			inline VkPipelineLayout layout() const { return m_pipeline_layout; }
			inline VkPipeline value() const { return m_pipeline; }
		};
	}
}
