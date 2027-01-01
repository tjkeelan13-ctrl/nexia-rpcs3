#pragma once

#include "RSXFragmentProgram.h"
#include "RSXVertexProgram.h"

#include "Utilities/mutex.h"
#include "util/logs.hpp"
#include "util/fnv_hash.hpp"
#include "util/v128.hpp"
#include <util/bless.hpp>

#include <span>
#include <unordered_map>

#ifdef RPCS3_UWP
#include "Emu/Cell/timers.hpp"
#include "uwp/app/uwp_shader_cache.h"
#include "uwp/app/uwp_compile_work.h"
#include "uwp/app/uwp_ready_draw.h"
#include "uwp/app/uwp_scene_prediction.h"
#include "uwp/app/uwp_fragment_constants.h"
#include <algorithm>
#include <unordered_set>
#include <vector>
#endif

enum class SHADER_TYPE
{
	SHADER_TYPE_VERTEX,
	SHADER_TYPE_FRAGMENT
};

namespace program_hash_util
{
	struct vertex_program_utils
	{
		struct vertex_program_metadata
		{
			bit_set<rsx::max_vertex_program_instructions> instruction_mask;
			u32 ucode_length;
			u32 referenced_textures_mask;
			u16 referenced_inputs_mask;
			u16 reserved;
		};

		static usz get_vertex_program_ucode_hash(const RSXVertexProgram &program);

		static vertex_program_metadata analyse_vertex_program(const u32* data, u32 entry, RSXVertexProgram& dst_prog);
	};

	struct vertex_program_storage_hash
	{
		usz operator()(const RSXVertexProgram &program) const;
	};

	struct vertex_program_compare
	{
		static bool compare_properties(const RSXVertexProgram& binary1, const RSXVertexProgram& binary2);

		bool operator()(const RSXVertexProgram &binary1, const RSXVertexProgram &binary2) const;
	};

	struct fragment_program_utils
	{
		struct fragment_program_metadata
		{
			u32 program_start_offset;
			u32 program_ucode_length;
			u32 program_constants_buffer_length;
			u16 referenced_textures_mask;
			u16 bx2_texture_reads_mask;

			bool has_pack_instructions;
			bool has_branch_instructions;
			bool is_nop_shader;           // Does this affect Z-pass testing???
		};

		/**
		* returns true if the given source Operand is a constant
		*/

		static bool is_any_src_constant(v128 sourceOperand);

		static usz get_fragment_program_ucode_size(const void* ptr);

		static fragment_program_metadata analyse_fragment_program(const void* ptr);

		static usz get_fragment_program_ucode_hash(const RSXFragmentProgram &program);
	};

	struct fragment_program_storage_hash
	{
		usz operator()(const RSXFragmentProgram &program) const;
	};

	struct fragment_program_compare
	{
		static bool compare_properties(const RSXFragmentProgram& binary1, const RSXFragmentProgram& binary2);

		bool operator()(const RSXFragmentProgram &binary1, const RSXFragmentProgram &binary2) const;
	};
}

namespace rsx
{
	struct program_cache_hint_t
	{
		template <typename T>
		T* get_fragment_program() const
		{
			return utils::bless<T>(m_cached_fragment_program);
		}

		template <typename T>
		T* get_vertex_program() const
		{
			return utils::bless<T>(m_cached_vertex_program);
		}

		bool has_vertex_program() const
		{
			return m_cached_vertex_program != nullptr;
		}

		bool has_fragment_program() const
		{
			return m_cached_fragment_program != nullptr;
		}

		// Invalidate caches if the renderer state shows they are out of date
		void invalidate(u32 flags);

		// Invalidate vertex program if the cached program is not compatible with the incoming
		void invalidate_vertex_program(const RSXVertexProgram& p);

		// Invalidate fragment program if the cached program is not compatible with the incoming
		void invalidate_fragment_program(const RSXFragmentProgram& p);

		// Helper - optionally cache the vertex program if possible
		static void cache_vertex_program(program_cache_hint_t* cache, const RSXVertexProgram& ref, void* vertex_program);

		// Helper - optionally cache the fragment program if possible
		static void cache_fragment_program(program_cache_hint_t* cache, const RSXFragmentProgram& ref, void* fragment_program);

	protected:
		void* m_cached_fragment_program = nullptr;
		void* m_cached_vertex_program = nullptr;

		RSXFragmentProgram m_cached_fp_properties;
		RSXVertexProgram m_cached_vp_properties;
	};

	void write_fragment_constants_to_buffer(const std::span<f32>& buffer, const RSXFragmentProgram& rsx_prog, const std::vector<u32>& offsets_cache, bool sanitize = true);
}


/**
* Cache for program help structure (blob, string...)
* The class is responsible for creating the object so the state only has to call getGraphicPipelineState
* Template argument is a struct which has the following type declaration :
* - a typedef VertexProgramData to a type that encapsulate vertex program info. It should provide an Id member.
* - a typedef FragmentProgramData to a types that encapsulate fragment program info. It should provide an Id member and a fragment constant offset vector.
* - a typedef PipelineData encapsulating monolithic program.
* - a typedef pipeline_properties to a type that encapsulate various state info relevant to program compilation (alpha test, primitive type,...)
* - a	typedef ExtraData type that will be passed to the buildProgram function.
* It should also contains the following function member :
* - static void recompile_fragment_program(RSXFragmentProgram *RSXFP, FragmentProgramData& fragmentProgramData, usz ID);
* - static void recompile_vertex_program(RSXVertexProgram *RSXVP, VertexProgramData& vertexProgramData, usz ID);
* - static PipelineData build_program(VertexProgramData &vertexProgramData, FragmentProgramData &fragmentProgramData, const pipeline_properties &pipeline_properties, const ExtraData& extraData);
* - static void validate_pipeline_properties(const VertexProgramData &vertexProgramData, const FragmentProgramData &fragmentProgramData, pipeline_properties& props);
*/
template<typename backend_traits>
class program_state_cache
{
	using pipeline_storage_type = typename backend_traits::pipeline_storage_type;
	using pipeline_type = typename backend_traits::pipeline_type;
	using pipeline_properties = typename backend_traits::pipeline_properties;
	using vertex_program_type = typename backend_traits::vertex_program_type;
	using fragment_program_type = typename backend_traits::fragment_program_type;

	using binary_to_vertex_program = std::unordered_map<RSXVertexProgram, vertex_program_type, program_hash_util::vertex_program_storage_hash, program_hash_util::vertex_program_compare> ;
	using binary_to_fragment_program = std::unordered_map<RSXFragmentProgram, fragment_program_type, program_hash_util::fragment_program_storage_hash, program_hash_util::fragment_program_compare>;

	using pipeline_data_type = std::tuple<pipeline_type*, const vertex_program_type*, const fragment_program_type*>;

	struct pipeline_key
	{
		u32 vertex_program_id;
		u32 fragment_program_id;
		pipeline_properties properties;
	};

	struct pipeline_key_hash
	{
		usz operator()(const pipeline_key &key) const
		{
#ifdef RPCS3_UWP
			if constexpr (requires { key.properties.renderpass_key; key.properties.state.ds.depthCompareOp; })
			{
				const auto& state = key.properties.state;
				return uwp_work::draw_hash(key.vertex_program_id, key.fragment_program_id, key.properties.renderpass_key,
					state.ia.topology, state.ds.depthCompareOp, state.ds.depthWriteEnable, state.cs.attachmentCount);
			}
#endif
			usz hashValue = 0;
			hashValue ^= rpcs3::hash_base<unsigned>(key.vertex_program_id);
			hashValue ^= rpcs3::hash_base<unsigned>(key.fragment_program_id);
			hashValue ^= rpcs3::hash_struct<pipeline_properties>(key.properties);
			return hashValue;
		}
	};

	struct pipeline_key_compare
	{
		bool operator()(const pipeline_key &key1, const pipeline_key &key2) const
		{
			return (key1.vertex_program_id == key2.vertex_program_id) && (key1.fragment_program_id == key2.fragment_program_id) && (key1.properties == key2.properties);
		}
	};

protected:
	using decompiler_callback_t = std::function<void(const pipeline_properties&, const RSXVertexProgram&, const RSXFragmentProgram&)>;

	shared_mutex m_vertex_mutex;
	shared_mutex m_fragment_mutex;
	mutable shared_mutex m_pipeline_mutex;
	shared_mutex m_decompiler_mutex;

	atomic_t<usz> m_next_id = 0;
#ifdef RPCS3_UWP
	uwp_shader::pipeline_expiry m_expiry;
	// Stages are owned by node-based maps until the compiler pool is
	// joined. Retain only exact keys validated in this session.
	struct warm_recipe
	{
		pipeline_key key;
		const vertex_program_type* vp;
		const fragment_program_type* fp;
		bool preloaded;
		bool deferred;
	};
	uwp_shader::scene_plan m_plan;
	std::unordered_map<u64, warm_recipe> m_recipes;
	std::weak_ptr<uwp_work::draw_demand> m_prediction;
	u64 m_prediction_hint{};
	unsigned m_cooldown{};
	// Node addresses survive unordered_map rehash. Pending nodes are
	// excluded from eviction and are removed here on publication.
	std::unordered_map<const pipeline_storage_type*, uwp_work::demand> m_pending_draws;
	// A completed failure is neither a pending job nor a resident pipeline.
	// Use full key equality, never the scene hint. Reset with this renderer.
	std::unordered_set<pipeline_key, pipeline_key_hash, pipeline_key_compare> m_rejected_draws;
	bool m_last_draw_rejected{}; // Only the RSX demand lookup writes this flag.

	void reject_draw(const pipeline_key& key)
	{
		std::lock_guard lock(m_pipeline_mutex);
		const auto it = m_storage.find(key);
		if (it == m_storage.end() || it->second) return;
		m_pending_draws.erase(&it->second);
		m_rejected_draws.insert(key);
		m_storage.erase(it);
	}
#endif
	bool m_cache_miss_flag = false; // Set if last lookup did not find any usable cached programs

	binary_to_vertex_program m_vertex_shader_cache;
	binary_to_fragment_program m_fragment_shader_cache;
	std::unordered_map<pipeline_key, pipeline_storage_type, pipeline_key_hash, pipeline_key_compare> m_storage;

	decompiler_callback_t notify_pipeline_compiled;

	vertex_program_type __null_vertex_program;
	fragment_program_type __null_fragment_program;
	pipeline_storage_type __null_pipeline_handle;

	/// bool here to inform that the program was preexisting.
	std::tuple<const vertex_program_type&, bool> search_vertex_program(
		rsx::program_cache_hint_t* cache_hint,
		const RSXVertexProgram& rsx_vp)
	{
		if (cache_hint && cache_hint->has_vertex_program())
		{
			// The caller guarantees that the cached vertex program is correct.
			return std::forward_as_tuple(*cache_hint->get_vertex_program<vertex_program_type>(), true);
		}

		bool recompile = false;
		vertex_program_type* new_shader;
		{
			reader_lock lock(m_vertex_mutex);

			const auto& I = m_vertex_shader_cache.find(rsx_vp);
			if (I != m_vertex_shader_cache.end())
			{
				rsx::program_cache_hint_t::cache_vertex_program(cache_hint, rsx_vp, &(I->second));
				return std::forward_as_tuple(I->second, true);
			}

			rsx_log.trace("VP not found in buffer!");

			lock.upgrade();
			auto [it, inserted] = m_vertex_shader_cache.try_emplace(rsx_vp);
			new_shader = &(it->second);
			recompile = inserted;
		}

		if (recompile)
		{
			backend_traits::recompile_vertex_program(rsx_vp, *new_shader, m_next_id++);
		}

		rsx::program_cache_hint_t::cache_vertex_program(cache_hint, rsx_vp, new_shader);
		return std::forward_as_tuple(*new_shader, false);
	}

	/// bool here to inform that the program was preexisting.
	std::tuple<const fragment_program_type&, bool> search_fragment_program(rsx::program_cache_hint_t* cache_hint, const RSXFragmentProgram& rsx_fp)
	{
		if (cache_hint && cache_hint->has_fragment_program())
		{
			// The caller guarantees that the cached fragemnt program is correct.
			return std::forward_as_tuple(*cache_hint->get_fragment_program<fragment_program_type>(), true);
		}

		bool recompile = false;
		typename binary_to_fragment_program::iterator it;
		fragment_program_type* new_shader;
		{
			reader_lock lock(m_fragment_mutex);

			const auto& I = m_fragment_shader_cache.find(rsx_fp);
			if (I != m_fragment_shader_cache.end())
			{
				rsx::program_cache_hint_t::cache_fragment_program(cache_hint, rsx_fp, &(I->second));
				return std::forward_as_tuple(I->second, true);
			}

			rsx_log.trace("FP not found in buffer!");

			lock.upgrade();
			std::tie(it, recompile) = m_fragment_shader_cache.try_emplace(rsx_fp);
			new_shader = &(it->second);
		}

		if (recompile)
		{
			it->first.clone_data();
			backend_traits::recompile_fragment_program(rsx_fp, *new_shader, m_next_id++);
		}

		rsx::program_cache_hint_t::cache_fragment_program(cache_hint, rsx_fp, new_shader);
		return std::forward_as_tuple(*new_shader, false);
	}

public:
	program_state_cache() = default;
	~program_state_cache()
	{}

#ifdef RPCS3_UWP
	// A cached descriptor and a live validated key use the same hint.
	// Stale descriptors may fail to match. Only an exact in-memory recipe
	// can ever be submitted to the compiler.
	static u64 scene_hint(const RSXVertexProgram& vp, const RSXFragmentProgram& fp, const pipeline_properties& properties)
	{
		const usz stages = rpcs3::hash64(program_hash_util::vertex_program_storage_hash{}(vp),
			program_hash_util::fragment_program_storage_hash{}(fp));
		return rpcs3::hash64(stages, rpcs3::hash_struct<pipeline_properties>(properties));
	}

	// Only after the read workers have joined. They can insert a shader
	// before its output masks are initialized. Hash the exact normalized
	// properties used by get_graphics_pipeline, never the raw disk copy.
	u64 preload_hint(const RSXVertexProgram& vp, const RSXFragmentProgram& fp, pipeline_properties properties)
	{
		const auto& vertex = std::get<0>(search_vertex_program(nullptr, vp));
		const auto& fragment = std::get<0>(search_fragment_program(nullptr, fp));
		backend_traits::validate_pipeline_properties(vertex, fragment, properties);
		return scene_hint(vp, fp, properties);
	}

	// Read-only second chance after the normal missed-draw yield. Check
	// the full render state, including the output mask, exactly as on the
	// first lookup. No demand update, duplicate compilation or cache I/O.
	pipeline_type* find_published(const vertex_program_type& vp, const fragment_program_type& fp,
		const pipeline_properties& properties)
	{
		pipeline_key key = {vp.id, fp.id, properties};
		backend_traits::validate_pipeline_properties(vp, fp, key.properties);
		reader_lock lock(m_pipeline_mutex);
		if (auto it = m_storage.find(key); it != m_storage.end() && it->second)
		{
			it->second->uwp_last_use.store(get_system_time(), std::memory_order_relaxed);
			return it->second.get();
		}
		return nullptr;
	}
#endif

	template<typename... Args>
	pipeline_data_type get_graphics_pipeline(
		rsx::program_cache_hint_t* cache_hint,
		const RSXVertexProgram& vertex_shader,
		const RSXFragmentProgram& fragment_shader,
		pipeline_properties& pipeline_properties,
		bool compile_async,
		bool allow_notification,
#ifdef RPCS3_UWP
		bool hud_candidate,
#endif
		Args&& ...args
	)
	{
		const auto& vp_search = search_vertex_program(cache_hint, vertex_shader);
		const auto& fp_search = search_fragment_program(cache_hint, fragment_shader);

		const bool already_existing_fragment_program = std::get<1>(fp_search);
		const bool already_existing_vertex_program = std::get<1>(vp_search);
		const vertex_program_type& vertex_program = std::get<0>(vp_search);
		const fragment_program_type& fragment_program = std::get<0>(fp_search);
		pipeline_key key = { vertex_program.id, fragment_program.id, pipeline_properties };
#ifdef RPCS3_UWP
		// Fragment outputs can mask off color writes. Do this even on the first
		// draw, without changing the RSX state reused by the next shader.
		backend_traits::validate_pipeline_properties(vertex_program, fragment_program, key.properties);

		uwp_work::demand misses;
		u64 hint = 0;
		auto observe = [&](const pipeline_storage_type& slot)
		{
			if (slot)
			{
				const auto now = get_system_time();
				const auto last = slot->uwp_last_use.load(std::memory_order_relaxed);
				slot->uwp_last_use.store(now, std::memory_order_relaxed);
				if (allow_notification && slot->uwp_hint)
				{
					if (!slot->uwp_observed)
					{
						slot->uwp_observed = true;
						m_plan.observe(slot->uwp_hint, slot->uwp_predicted);
						if (slot->uwp_predicted) ++m_plan.ready_hits;
					}
					else if (now > last && now - last >= 5'000'000)
					{
						slot->uwp_returned = true;
						m_plan.observe(slot->uwp_hint, true);
					}
				}
			}
			else if (allow_notification)
			{
				if (auto pending = m_pending_draws.find(&slot); pending != m_pending_draws.end())
					pending->second->observe(hud_candidate);
			}
		};
#endif
		// Parallel preload lookups have no HUD and must not write the render thread's flag.
		const auto set_miss = [&](bool missed, [[maybe_unused]] bool rejected = false)
		{
#ifdef RPCS3_UWP
			if (!allow_notification) return;
			m_last_draw_rejected = rejected;
#endif
			m_cache_miss_flag = missed;
		};

		if (already_existing_vertex_program && already_existing_fragment_program)
		{
			// There is a high chance the pipeline object was compiled if the two shaders already existed before
#ifndef RPCS3_UWP
			backend_traits::validate_pipeline_properties(vertex_program, fragment_program, pipeline_properties);
#endif

			reader_lock lock(m_pipeline_mutex);
			if (const auto I = m_storage.find(key); I != m_storage.end())
			{
				set_miss(I->second == __null_pipeline_handle);
#ifdef RPCS3_UWP
				observe(I->second);
#endif
				return { I->second.get(), &vertex_program, &fragment_program };
			}
#ifdef RPCS3_UWP
			if (m_rejected_draws.contains(key))
			{
				set_miss(false, true);
				return { nullptr, &vertex_program, &fragment_program };
			}
#endif
		}

		{
			std::lock_guard lock(m_pipeline_mutex);

			// Check if another submission completed in the mean time
			if (const auto I = m_storage.find(key); I != m_storage.end())
			{
				set_miss(I->second == __null_pipeline_handle);
#ifdef RPCS3_UWP
				observe(I->second);
#endif
				return { I->second.get(), &vertex_program, &fragment_program };
			}

#ifdef RPCS3_UWP
			if (m_rejected_draws.contains(key))
			{
				set_miss(false, true);
				return { nullptr, &vertex_program, &fragment_program };
			}
			if (m_plan.enabled)
			{
				// Only on insertion, never hash guest code per draw. A hint
				// collision can change ordering, never the key used for a draw.
				hint = scene_hint(vertex_shader, fragment_shader, key.properties);
				// Keep first-session preloads too, even without a saved route.
				auto it = m_recipes.find(hint);
				if (hint && it == m_recipes.end() && m_recipes.size() < uwp_shader::scene_plan::capacity)
				{
					// Only the synchronous disk preload may leave a recipe
					// unlinked. Keep both stages and the normal demand path.
					const bool postpone = !allow_notification && !compile_async &&
						m_plan.postpone_preload(hint, key.vertex_program_id, key.fragment_program_id);
					m_recipes.emplace(hint, warm_recipe{key, &vertex_program, &fragment_program, !allow_notification, postpone});
					if (postpone) return { nullptr, &vertex_program, &fragment_program };
					if (allow_notification)
					{
						if (already_existing_vertex_program && already_existing_fragment_program) ++m_plan.new_states;
						else ++m_plan.new_stages;
					}
				}
				else if (it != m_recipes.end() && pipeline_key_compare{}(it->second.key, key))
				{
					if (!allow_notification && !compile_async && it->second.deferred)
						return { nullptr, &vertex_program, &fragment_program };
					if (allow_notification)
					{
						if (it->second.deferred) ++m_plan.late_links;
						else
						{
							++m_plan.reclaims;
							m_plan.from_preload += it->second.preloaded;
						}
					}
					const bool deferred = std::exchange(it->second.deferred, false);
					// Only the exact recipe above may supersede a prediction.
					// A running deferred link already owns the exact stages and
					// persisted descriptor. Let it publish for an asynchronous
					// draw. Synchronous builds never wait for a prediction.
					if (allow_notification && hint == m_prediction_hint)
					{
						if (auto prediction = m_prediction.lock())
						{
							if (compile_async && (m_plan.fight || deferred) && it->second.preloaded && prediction->adopt_or_cancel())
							{
								++m_plan.adopted;
								m_plan.observe(hint, true);
								prediction->requested = get_system_time();
								prediction->observe(hud_candidate);
								m_pending_draws.emplace(&m_storage[key], prediction);
								set_miss(true);
								return { nullptr, &vertex_program, &fragment_program };
							}
							prediction->superseded.store(true, std::memory_order_release);
						}
					}
				}
				if (allow_notification) m_plan.observe(hint, true);
			}
#endif
			// Only a real build owns a placeholder. A deferred recipe must
			// remain absent so either prediction or a draw can submit it.
			auto& slot = m_storage[key];
			slot = std::move(__null_pipeline_handle);
#ifdef RPCS3_UWP
			if (allow_notification && compile_async)
			{
				// Give a new menu draw its weight before a worker scans the
				// queue, even when the game only submits the quad once.
				misses = std::make_shared<uwp_work::draw_demand>(hud_candidate ? uwp_work::miss_weight(true) : 0u);
				misses->requested = get_system_time();
				m_pending_draws.emplace(&slot, misses);
			}
#endif
			set_miss(true);
		}

		rsx_log.notice("Add program (vp id = %d, fp id = %d)", vertex_program.id, fragment_program.id);

		std::function<pipeline_type* (pipeline_storage_type&)> callback;

		if (allow_notification)
		{
			callback = [this, vertex_shader, fragment_shader_ = RSXFragmentProgram::clone(fragment_shader), key
#ifdef RPCS3_UWP
				, hint
#endif
			]
			(pipeline_storage_type& pipeline) -> pipeline_type*
			{
				if (!pipeline)
				{
#ifdef RPCS3_UWP
					reject_draw(key);
#endif
					return nullptr;
				}

				rsx_log.success("Program compiled successfully");
#ifndef RPCS3_UWP
				notify_pipeline_compiled(key.properties, vertex_shader, fragment_shader_);
#endif
				auto* ready = pipeline.get();
				{
					std::lock_guard lock(m_pipeline_mutex);
#ifdef RPCS3_UWP
					const auto published = get_system_time();
					ready->uwp_last_use.store(published, std::memory_order_relaxed);
					ready->uwp_hint = hint;
					ready->uwp_observed = true;
#endif
					auto& slot = m_storage[key];
#ifdef RPCS3_UWP
					if (auto pending = m_pending_draws.find(&slot); pending != m_pending_draws.end())
					{
						const auto& job = *pending->second;
						uwp_work::record_ready(job.requested, published);
						if (m_plan.fight) uwp_work::mk36.publish(job.queue_us, ready->uwp_driver_us);
						uwp_work::publication.observe(job.requested, job.claimed, job.queue_us, ready->uwp_driver_us, published);
						m_pending_draws.erase(pending);
					}
#endif
					slot = std::move(pipeline);
#ifdef RPCS3_UWP
					uwp_work::ready_draw::published.fetch_add(1, std::memory_order_release);
#endif
				}
#ifdef RPCS3_UWP
				// Let the RSX use the finished pipeline while this worker persists
				// its own copies of the inputs. Never hold the cache lock across I/O.
				notify_pipeline_compiled(key.properties, vertex_shader, fragment_shader_);
#endif
				return ready;
			};
		}
		else
		{
			callback = [this, key
#ifdef RPCS3_UWP
				, hint
#endif
			](pipeline_storage_type& pipeline) -> pipeline_type*
			{
				if (!pipeline)
				{
#ifdef RPCS3_UWP
					reject_draw(key);
#endif
					return nullptr;
				}

				std::lock_guard lock(m_pipeline_mutex);
				auto& pipe_result = m_storage[key];
				pipe_result = std::move(pipeline);
#ifdef RPCS3_UWP
				pipe_result->uwp_last_use.store(get_system_time(), std::memory_order_relaxed);
				pipe_result->uwp_hint = hint;
#endif
				return pipe_result.get();
			};
		}

		auto result = backend_traits::build_pipeline(
			vertex_program,                 // VS, must already be decompiled and recompiled above
			fragment_program,               // FS, must already be decompiled and recompiled above
#ifdef RPCS3_UWP
			key.properties,                 // Match the cache lookup and disk descriptor
#else
			pipeline_properties,             // Pipeline state
#endif
			compile_async,                  // Allow asynchronous compilation
			std::move(callback),            // Insertion and notification callback
#ifdef RPCS3_UWP
			std::move(misses),
#endif
			std::forward<Args>(args)...);   // Other arguments

#ifdef RPCS3_UWP
		// An async submission returns null before its callback, even on success.
		if (!compile_async && !result) set_miss(false, true);
#endif
		return { result, &vertex_program, &fragment_program };
	}

	void fill_fragment_constants_buffer(std::span<f32> dst_buffer, const fragment_program_type& fragment_program, const RSXFragmentProgram& rsx_prog, bool sanitize = false) const
	{
#ifdef RPCS3_UWP
		// The guest can replace a program between prefetch and the draw.
		// Check the *whole* table before the first 16-byte load or store.
		if (!uwp_shader::check_constants(dst_buffer, rsx_prog.get_data(), rsx_prog.ucode_length, fragment_program.constant_offsets))
		{
			static std::atomic<bool> reported{false};
			if (!reported.exchange(true, std::memory_order_relaxed))
				rsx_log.warning("UWP: skipped stale fragment constants during a shader change");
			return;
		}
#else
		if (dst_buffer.size_bytes() < (fragment_program.constant_offsets.size() * 16))
		{
			// This can happen if CELL alters the shader after it has been loaded by RSX.
			rsx_log.error("Insufficient constants buffer size passed to fragment program! Corrupt shader?");
			return;
		}
#endif

		rsx::write_fragment_constants_to_buffer(dst_buffer, rsx_prog, fragment_program.constant_offsets, sanitize);
	}

#ifdef RPCS3_UWP
	uwp_shader::scene_plan& predictions() { return m_plan; }
	bool last_draw_rejected() const { return m_last_draw_rejected; }

	// Called on a game flip. A prediction NEVER reserves a null cache slot.
	// Even a synchronous producer racing this compile must be able to build
	// the exact state immediately. Losers are unused and can be destroyed.
	template <typename Burst, typename Idle>
	void warm_next(unsigned limit, Burst* burst, Idle idle)
	{
		if (!m_plan.pending() || !m_prediction.expired()) return;
		if (m_cooldown) { --m_cooldown; return; }
		if (!idle()) return;
		u64 token = 0;
		const warm_recipe* recipe = nullptr;
		{
			reader_lock lock(m_pipeline_mutex);
			if (!m_pending_draws.empty() || m_storage.size() >= limit) return;
			token = m_plan.next([&](u64 id)
			{
				auto it = m_recipes.find(id);
				if (it == m_recipes.end() || m_storage.contains(it->second.key) ||
					m_rejected_draws.contains(it->second.key)) return false;
				recipe = &it->second;
				return true;
			});
		}
		if (!token) return;
		auto job = std::make_shared<uwp_work::draw_demand>();
		job->speculative = true;
		m_prediction = job;
		m_prediction_hint = token;
		// Keep one job at a time. Only shorten the delay when a matching
		// scene is about to need the result. Live work still wins admission.
		m_cooldown = m_plan.rank(token) > uwp_shader::scene_plan::retain - 32 ? 0u : 3u;
		++m_plan.scheduled;
		auto complete = [this, token, key = recipe->key, job, limit](pipeline_storage_type& result) -> pipeline_type*
		{
			if (!job->speculative) return nullptr;
			std::lock_guard lock(m_pipeline_mutex);
			if (job->finish_prediction())
			{
				// Only this callback may fill an adopted null slot. Never
				// drop it because the speculative budget changed mid-call.
				auto slot = m_storage.find(key);
				if (slot == m_storage.end() || slot->second) return nullptr;
				const auto pending = m_pending_draws.find(&slot->second);
				if (pending == m_pending_draws.end() || pending->second != job) return nullptr;
				m_pending_draws.erase(pending);
				if (!result)
				{
					m_rejected_draws.insert(key);
					m_storage.erase(slot);
					return nullptr;
				}
				const auto published = get_system_time();
				result->uwp_hint = token;
				result->uwp_observed = true;
				result->uwp_last_use.store(published, std::memory_order_relaxed);
				slot->second = std::move(result);
				uwp_work::record_ready(job->requested, published);
				uwp_work::ready_draw::published.fetch_add(1, std::memory_order_release);
				return slot->second.get();
			}
			// A cancelled prediction has no callback. A superseding
			// synchronous build has its own publication path.
			if (job->superseded.load(std::memory_order_acquire) || m_storage.contains(key) ||
				m_rejected_draws.contains(key)) return nullptr;
			if (!result)
			{
				m_rejected_draws.insert(key);
				return nullptr;
			}
			if (m_storage.size() >= limit) return nullptr;
			if (auto it = m_recipes.find(token); it != m_recipes.end()) it->second.deferred = false;
			result->uwp_hint = token;
			result->uwp_predicted = true;
			result->uwp_last_use.store(get_system_time(), std::memory_order_relaxed);
			return m_storage.emplace(key, std::move(result)).first->second.get();
		};
		backend_traits::build_pipeline(*recipe->vp, *recipe->fp, recipe->key.properties, true,
			std::move(complete), std::move(job), burst);
	}

	// Xbox memory budget: every live pipeline costs host memory in the D3D12 translation layer, and RPCS3
	// keeps them all. When more than max_live exist, hand the least recently used ones that have not been
	// looked up for min_idle_us to dispose (deferred destruction) until 7/8 of max_live are left. They are
	// rebuilt from their (kept) shaders when needed again. Returns how many were evicted.
	template <typename Disposer>
	usz evict_idle_pipelines(usz max_live, u64 min_idle_us, const pipeline_type* keep1, const pipeline_type* keep2, Disposer&& dispose, usz max_retired = 0, bool predict = false)
	{
		if (!max_live) return 0;

		std::vector<pipeline_storage_type> retired;
		{
			std::lock_guard lock(m_pipeline_mutex);
			if (m_storage.size() <= max_live) return 0;
			const bool order = predict && m_plan.enabled;
			retired = m_expiry.collect(m_storage, max_live, min_idle_us, get_system_time(), keep1, keep2, max_retired,
				[&](const auto& program)
				{
					return order ? m_plan.retention(program.uwp_hint, program.uwp_observed, program.uwp_returned) : 0u;
				});
			if (order)
				for (const auto& program : retired)
					m_plan.retired(program->uwp_hint, !program->uwp_observed && !program->uwp_predicted);
		}
		// Defer destruction through Vulkan GC without blocking new pipeline publication.
		for (auto& pipeline : retired) dispose(pipeline);
		return retired.size();
	}

	usz pipeline_count() const
	{
		reader_lock lock(m_pipeline_mutex);
		return m_storage.size();
	}
#endif

	void clear()
	{
		std::scoped_lock lock(m_vertex_mutex, m_fragment_mutex, m_decompiler_mutex, m_pipeline_mutex);

		notify_pipeline_compiled = {};
		m_fragment_shader_cache.clear();
		m_vertex_shader_cache.clear();
		m_storage.clear();
#ifdef RPCS3_UWP
		m_pending_draws.clear();
		m_rejected_draws.clear();
		m_last_draw_rejected = false;
		m_expiry = {};
		m_recipes.clear();
		m_prediction.reset();
		m_prediction_hint = 0;
		if (m_plan.postponed)
			rsx_log.notice("UWP: %u of %u deferred pipeline links requested by a draw before prediction was ready", m_plan.late_links, m_plan.postponed);
		m_plan = {};
		m_cooldown = 0;
#endif
	}
};
