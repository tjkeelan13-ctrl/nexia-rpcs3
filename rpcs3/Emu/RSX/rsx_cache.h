#pragma once
#include "../system_config.h"
#include "Utilities/File.h"
#include "Utilities/lockless.h"
#include "Utilities/Thread.h"
#include "Common/bitfield.hpp"
#include "Common/unordered_map.hpp"
#include "Emu/System.h"
#include "Emu/cache_utils.hpp"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/Program/RSXVertexProgram.h"
#include "Emu/RSX/Program/RSXFragmentProgram.h"
#include "Overlays/Shaders/shader_loading_dialog.h"

#ifdef RPCS3_UWP
#include "uwp/app/uwp_shader_cache.h"
#include "uwp/app/uwp_scene_prediction.h"
#include "uwp/app/uwp_spu_defaults.h"
#include "uwp/app/uwp_pipeline_store.h"
#include "uwp/app/uwp_spirv_cache.h"
#include <thread>

namespace uwp_shader
{
	// VKGSRender.cpp keeps the Windows I/O declarations out of shared RSX headers.
	bool descriptor_checksum(std::string_view source, descriptor_index::digest& key);
	bool replace_cache_file(const std::string& path, const void* data, std::size_t size);
}
#endif

#include <chrono>

#include "util/sysinfo.hpp"
#include "util/fnv_hash.hpp"

namespace rsx
{
	template <typename pipeline_storage_type, typename backend_storage>
	class shaders_cache
	{
		using unpacked_type = lf_fifo<std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram>,
#ifdef ANDROID
		200
#else
		1000 // TODO: Determine best size
#endif
		>;

		struct pipeline_data
		{
			u64 vertex_program_hash;
			u64 fragment_program_hash;
			u64 pipeline_storage_hash;

			u32 vp_ctrl0;
			u32 vp_ctrl1;
			u32 vp_texture_dimensions;
			u32 vp_reserved_0;
			u64 vp_instruction_mask[9];

			u32 vp_base_address;
			u32 vp_entry;
			u16 vp_jump_table[32];

			u16 vp_multisampled_textures;
			u16 vp_reserved_1;
			u32 vp_reserved_2;

			u32 fp_ctrl;
			u32 fp_texture_dimensions;
			u32 fp_texcoord_control;
			u16 fp_height;
			u16 fp_pixel_layout;
			u16 fp_lighting_flags;
			u16 fp_shadow_textures;
			u16 fp_redirected_textures;
			u16 fp_multisampled_textures;
			u8  fp_mrt_count;
			u8  fp_reserved0;
			u16 fp_reserved1;
			u32 fp_reserved2;

			pipeline_storage_type pipeline_properties;
		};

		std::string version_prefix;
		std::string root_path;
		std::string pipeline_class_name;
		lf_fifo<std::unique_ptr<u8[]>, 100> fragment_program_data;

		backend_storage& m_storage;
#ifdef RPCS3_UWP
		uwp_shader::link_schedule link_order;
		std::string descriptor_index_path;
		uwp_shader::recent_files vertex_files, fragment_files;
		uwp_shader::recent_descriptors<pipeline_data> descriptor_files;
		uwp_shader::write_queue<pipeline_data> writes;
		std::thread writer;
		bool draining = false;
		std::shared_ptr<uwp_shader::spirv_cache> compiled_shaders;

		bool replace_file(const std::string& path, const void* data, usz size)
		{
			if (uwp_shader::replace_cache_file(path, data, size))
				return true;
			// The drive may have disappeared. Recheck both stages on retry.
			fragment_files.invalidate_owned();
			vertex_files.invalidate_owned();
			return false;
		}

		void write_shaders()
		{
			thread_ctrl::scoped_priority low_priority(-1);
			writes.run([this](bool fragment, u64 hash, const void* data, usz size)
			{
				auto& files = fragment ? fragment_files : vertex_files;
				return files.check_owned(hash, size, [&]
				{
					const auto path = fmt::format("%s/raw/%llX.%s", root_path, hash, fragment ? "fp" : "vp");
					if (fs::stat_t stat{}; fs::get_stat(path, stat) && !stat.is_directory && !stat.is_symlink && stat.size == size)
						return true;
					return replace_file(path, data, size);
				});
			}, [this](const pipeline_data& data)
			{
				if (!replace_file(descriptor_path(data), &data, sizeof(data)))
					return false;
				descriptor_files.remember(data);
				return true;
			});
		}
#endif

		static std::string get_message(u32 index, u32 processed, u32 entry_count)
		{
			return fmt::format("%s pipeline object %u of %u", index == 0 ? "Loading" : "Compiling", processed, entry_count);
		}

		void load_shaders(uint nb_workers, unpacked_type& unpacked, std::string& directory_path, std::vector<fs::dir_entry>& entries, u32 entry_count,
		    shader_loading_dialog* dlg)
		{
			atomic_t<u32> processed(0);
#ifdef RPCS3_UWP
			uwp_shader::preload reads;
			uwp_shader::descriptor_index packed;
			const bool use_index = !descriptor_index_path.empty() && entry_count >= 128 &&
				!fs::is_symlink(fs::get_parent_dir(descriptor_index_path)) &&
				packed.begin(entry_count, sizeof(pipeline_data));
			if (use_index)
			{
				fs::stat_t info{};
				if (fs::get_stat(descriptor_index_path, info) && !info.is_directory && !info.is_symlink &&
					info.size && info.size <= uwp_shader::descriptor_index::limit)
				{
					fs::file file{descriptor_index_path};
					std::string bytes(info.size, char{});
					if (file && file.size() == info.size && file.read(bytes.data(), info.size) == info.size)
						packed.restore(std::move(bytes), uwp_shader::descriptor_checksum);
				}
			}
			// The link pass is indexed by successfully unpacked slot, not by
			// raw directory position. Legacy restart strips preload only their
			// stages and cannot consume a scene-plan slot.
			std::vector<uwp_shader::scene_plan::stamp> hints;
			if constexpr (requires { m_storage.predictions(); })
			{
				const auto& plan = m_storage.predictions();
				const bool story = Emu.GetTitleID() == "BCUS98372" || Emu.GetTitleID() == "BCUS98148";
				if (plan.enabled && (plan.previous() < uwp_shader::scene_plan::capacity || story))
					hints.resize(link_order.keys.empty() ? std::min<u32>(entry_count, uwp_shader::scene_plan::capacity) : entry_count);
			}
#endif

			std::function<void(u32)> shader_load_worker = [&](u32 stop_at)
			{
				u32 pos;
				// Processed is incremented before work starts in order to avoid two workers working on the same shader
				while (((pos = processed++) < stop_at) && !Emu.IsStopped())
				{
					fs::dir_entry tmp = entries[pos];

					const auto filename = directory_path + "/" + tmp.name;
					pipeline_data pdata{};
#ifdef RPCS3_UWP
					const bool cacheable = use_index && !tmp.is_symlink && tmp.size == sizeof(pdata) && tmp.mtime > 0;
					const bool hit = cacheable && packed.lookup(tmp.name, tmp.mtime, &pdata) && descriptor_path(pdata) == filename;
					if (!hit)
#endif
					{
						fs::file f(filename);
						if (!f) continue;
						if (f.size() != sizeof(pipeline_data))
						{
							rsx_log.error("Removing cached pipeline object %s since it's not binary compatible with the current shader cache", tmp.name.c_str());
							fs::remove_file(filename);
							continue;
						}
						if (f.read(&pdata, sizeof(pdata)) != sizeof(pdata)) continue;
					}

#ifdef RPCS3_UWP
					// Old and new descriptor filenames share the same binary format.
					// Never reuse an attachment pointer from a previous process.
					if constexpr (requires { pdata.pipeline_properties.state.cs.pAttachments = pdata.pipeline_properties.state.att_state; })
					{
						auto& state = pdata.pipeline_properties.state;
						if (state.cs.attachmentCount > std::size(state.att_state))
							continue;
						state.cs.pAttachments = state.att_state;
					}
					auto entry = unpack(pdata, &reads);
#else
					auto entry = unpack(pdata);
#endif

					if (std::get<1>(entry).data.empty() || !std::get<2>(entry).ucode_length)
					{
						continue;
					}

#ifdef RPCS3_UWP
					// Both raw programs were read successfully. Compare the on-disk
					// descriptor form, without its temporary attachment pointer.
					if constexpr (requires { pdata.pipeline_properties.state.cs.pAttachments = nullptr; })
						pdata.pipeline_properties.state.cs.pAttachments = nullptr;
					descriptor_files.remember(pdata);
					if (cacheable && (hit || descriptor_path(pdata) == filename))
						packed.record(pos, tmp.name, tmp.mtime, &pdata, hit);
					// Select the startup variant on the decoded copy only. Compute
					// the order hint and link from the same input assembly.
					if constexpr (requires { m_storage.prepare_preload(std::get<0>(entry)); })
					{
						if (!m_storage.prepare_preload(std::get<0>(entry)))
						{
							m_storage.preload_programs(nullptr, std::get<1>(entry), std::get<2>(entry));
							continue;
						}
					}
					if constexpr (requires { m_storage.scene_hint(std::get<1>(entry), std::get<2>(entry), std::get<0>(entry)); })
					{
						if (link_order.keys.empty() && pos < hints.size() && tmp.mtime > 0)
							hints[pos] = {tmp.mtime, m_storage.scene_hint(std::get<1>(entry), std::get<2>(entry), std::get<0>(entry))};
					}
					if constexpr (requires { m_storage.preload_stages(std::get<1>(entry), std::get<2>(entry)); })
					{
						if (!link_order.keys.empty())
						{
							const auto stages = m_storage.preload_stages(std::get<1>(entry), std::get<2>(entry));
							const auto slot = unpacked.push_begin();
							link_order.keys[slot] = stages;
							if (slot < hints.size()) hints[slot].first = tmp.mtime;
							unpacked[slot] = std::move(entry);
							continue;
						}
					}
#endif
					m_storage.preload_programs(nullptr, std::get<1>(entry), std::get<2>(entry));

					unpacked[unpacked.push_begin()] = std::move(entry);
				}
				// Do not account for an extra shader that was never processed
				processed--;
			};

			await_workers(nb_workers, 0, shader_load_worker, processed, entry_count, dlg);
#ifdef RPCS3_UWP
			if (use_index && !Emu.IsStopped() && !dlg->skip_requested())
			{
				uwp_shader::launch19.descriptors = uwp_shader::launch_cost::pair(packed.hits(), entry_count);
				auto bytes = packed.finish(uwp_shader::descriptor_checksum);
				bool saved = false;
				if (!bytes.empty())
				{
					const auto dir = fs::get_parent_dir(descriptor_index_path);
					fs::device_stat info{};
					if (fs::create_path(dir) && !fs::is_symlink(dir) && fs::statfs(dir, info) &&
						uwp_shader::driver_cache::fits(bytes.size(), fs::get_dir_size(dir, 4096), info.avail_free))
						saved = uwp_shader::replace_cache_file(descriptor_index_path, bytes.data(), bytes.size());
				}
				rsx_log.notice("UWP: shader descriptors reused %u of %u, index written %u",
					packed.hits(), entry_count, static_cast<u32>(saved));
			}
			if constexpr (requires { m_storage.predictions(); })
			{
				auto& plan = m_storage.predictions();
				const bool story = Emu.GetTitleID() == "BCUS98372" || Emu.GetTitleID() == "BCUS98148";
				if (!link_order.keys.empty() && !Emu.IsStopped())
				{
					plan.seed_links(hints, link_order.hints, unpacked.size(), story, [&](unsigned slot)
					{
						const auto& [properties, vp, fp] = unpacked[slot];
						return m_storage.preload_hint(vp, fp, properties);
					});
				}
				else if (link_order.keys.empty())
					plan.seed(hints, hints.size() == entry_count, story);
			}
#endif
		}

		template <typename... Args>
		void compile_shaders(uint nb_workers, unpacked_type& unpacked, u32 entry_count, shader_loading_dialog* dlg, steady_clock::time_point skip_after, Args&&... args)
		{
			atomic_t<u32> processed(0);

			std::function<void(u32)> shader_comp_worker = [&](u32 stop_at)
			{
#ifdef RPCS3_UWP
				uwp_shader::link_scope scope;
#endif
				u32 pos;
				// Processed is incremented before work starts in order to avoid two workers working on the same shader
				while (((pos = processed++) < stop_at) && !Emu.IsStopped() && !dlg->skip_requested())
				{
#ifdef RPCS3_UWP
					auto& entry = unpacked[link_order.index(pos)];
#else
					auto& entry = unpacked[pos];
#endif
					m_storage.add_pipeline_entry(std::get<1>(entry), std::get<2>(entry), std::get<0>(entry), std::forward<Args>(args)...);
				}
				// Do not account for an extra shader that was never processed
				processed--;
			};

			await_workers(nb_workers, 1, shader_comp_worker, processed, entry_count, dlg, skip_after);
		}

		void await_workers(uint nb_workers, u8 step, std::function<void(u32)>& worker, atomic_t<u32>& processed, u32 entry_count, shader_loading_dialog* dlg,
			steady_clock::time_point skip_after = steady_clock::time_point::max())
		{
			bool skip_enabled = false;
			const auto update_skip = [&](steady_clock::time_point now)
			{
				if (!skip_enabled && now >= skip_after)
				{
					dlg->enable_hold_to_skip();
					skip_enabled = true;
				}
			};

#ifdef RPCS3_UWP
			uwp_shader::progress_gate gate;
			const auto report = [&](u32 value)
			{
				using namespace std::chrono;
				const auto start = steady_clock::now();
				if (!gate.due(value, entry_count, duration_cast<microseconds>(start.time_since_epoch()).count(), skip_enabled))
				{
					uwp_shader::launch19.combined.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				dlg->set_progress(step, get_message(step, value, entry_count), value);
				const auto elapsed = duration_cast<microseconds>(steady_clock::now() - start).count();
				gate.presented(elapsed);
				uwp_shader::launch19.progress_us.fetch_add(elapsed, std::memory_order_relaxed);
				uwp_shader::launch19.presented.fetch_add(1, std::memory_order_relaxed);
			};
#endif
			if (nb_workers == 1)
			{
				steady_clock::time_point last_update;

				// Call the worker function directly, stopping it prematurely to be able update the screen
				u32 stop_at = 0;
				do
				{
					stop_at = std::min(stop_at + 10, entry_count);

					worker(stop_at);

					// Only update the screen at about 60fps since updating it everytime slows down the process
					steady_clock::time_point now = steady_clock::now();
					if ((std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update) > 16ms) || (stop_at == entry_count))
					{
#ifdef RPCS3_UWP
						report(stop_at);
#else
						dlg->update_msg(step, get_message(step, stop_at, entry_count));
						dlg->set_value(step, stop_at);
#endif
						last_update = now;
					}

					update_skip(now);
				} while (stop_at < entry_count && !Emu.IsStopped() && !dlg->skip_requested());
			}
			else
			{
				named_thread_group workers("RSX Worker ", nb_workers, [&]()
				{
					worker(entry_count);
				});

				u32 current_progress = 0;
				u32 last_update_progress = 0;
				while ((current_progress < entry_count) && !Emu.IsStopped() && !dlg->skip_requested())
				{
					thread_ctrl::wait_for(16'000); // Around 60fps should be good enough

					if (Emu.IsStopped()) break;

					update_skip(steady_clock::now());

					current_progress = std::min(processed.load(), entry_count);

					if (last_update_progress != current_progress)
					{
						last_update_progress = current_progress;
#ifdef RPCS3_UWP
						report(current_progress);
#else
						dlg->update_msg(step, get_message(step, current_progress, entry_count));
						dlg->set_value(step, current_progress);
#endif
					}
				}
			}

			if (!Emu.IsStopped() && !dlg->skip_requested())
			{
				ensure(processed == entry_count);
			}
		}

	public:

		shaders_cache(backend_storage& storage, std::string pipeline_class, std::string version_prefix_str = "v1")
			: version_prefix(std::move(version_prefix_str))
			, pipeline_class_name(std::move(pipeline_class))
			, m_storage(storage)
		{
			if (!g_cfg.video.disable_on_disk_shader_cache)
			{
				if (std::string cache_path = rpcs3::cache::get_ppu_cache(); !cache_path.empty())
				{
					root_path = std::move(cache_path) + "shaders_cache/";
#ifdef RPCS3_UWP
					if (pipeline_class_name == "vulkan")
						compiled_shaders = uwp_shader::begin_spirv_cache(Emu.GetTitleID());
					writer = std::thread([this] { write_shaders(); });
#endif
				}
			}
		}

#ifdef RPCS3_UWP
		void set_descriptor_index(std::string path) { descriptor_index_path = std::move(path); }

		// Renderer thread only, once the pipeline producers have joined.
		// The writer consumes owned raw bytes and descriptors and never
		// touches m_storage. It can drain while GPU objects are released.
		void begin_drain()
		{
			if (draining || !writer.joinable()) return;
			draining = true;
			writes.close();
			if (compiled_shaders) uwp_shader::end_spirv_cache(compiled_shaders);
		}

		~shaders_cache()
		{
			if (!writer.joinable()) return;
			begin_drain();
			writer.join();
			const auto stats = writes.report();
			rsx_log.notice("UWP: shader writer saved %u, failed %u, merged %u, skipped %u, peak backlog %u",
				stats.saved, stats.failed, stats.merged, stats.skipped, stats.peak);
		}
#endif

		template <typename... Args>
		void load(shader_loading_dialog* dlg, Args&& ...args)
		{
#ifdef RPCS3_UWP
			uwp_shader::lbp2_preload.reset();
			uwp_shader::launch19.reset();
#endif
			if (root_path.empty())
			{
				return;
			}

			std::string directory_path = root_path + "/pipelines/" + pipeline_class_name + "/" + version_prefix;

			fs::dir root = fs::dir(directory_path);

			if (!root)
			{
				fs::create_path(directory_path);
				fs::create_path(root_path + "/raw");
				return;
			}

			std::vector<fs::dir_entry> entries;

			for (auto&& tmp : root)
			{
				if (tmp.is_directory)
					continue;
#ifdef RPCS3_UWP
				// An interrupted atomic replacement is never a live descriptor.
				if (tmp.name.ends_with(".tmp"))
					continue;
#endif

				entries.push_back(tmp);
			}

			u32 entry_count = ::size32(entries);

			if (!entry_count)
				return;

#ifndef RPCS3_UWP
			root.rewind();
#endif

			// Progress dialog
			std::unique_ptr<shader_loading_dialog> fallback_dlg;
			if (!dlg)
			{
				fallback_dlg = std::make_unique<shader_loading_dialog>();
				dlg = fallback_dlg.get();
			}

			dlg->create("Preloading cached shaders from disk.\nPlease wait...", "Shader Compilation");
			dlg->set_limit(0, entry_count);
			dlg->set_limit(1, entry_count);
			dlg->update_msg(0, get_message(0, 0, entry_count));
			dlg->update_msg(1, get_message(1, 0, entry_count));

			// The interpreter covers any pipelines we did not link, so the user may skip the linking step after a while
			const auto skip_after = g_cfg.video.shadermode == shader_mode::async_with_interpreter
				? steady_clock::now() + 60s
				: steady_clock::time_point::max();

			// Preload everything needed to compile the shaders
			unpacked_type unpacked;
			uint nb_workers = g_cfg.video.renderer == video_renderer::vulkan ? utils::get_thread_count() : 1;

#ifdef RPCS3_UWP
			if constexpr (requires { m_storage.predictions(); })
				// Stage sharing occurs in every game. Restrict this permutation
				// to automatic Vulkan caches with enough parallel link work.
				link_order.begin(entry_count, nb_workers, m_storage.predictions().enabled);
			const auto read_start = steady_clock::now();
#endif
			load_shaders(nb_workers, unpacked, directory_path, entries, entry_count, dlg);

			// Account for any invalid entries
			entry_count = unpacked.size();
#ifdef RPCS3_UWP
			rsx_log.notice("UWP: shader preload %u descriptors, %u link candidates in %u ms",
				entries.size(), entry_count, std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() - read_start).count());
			// Stage-only records have no second pass. Avoid a zero progress range.
			if (!entry_count)
			{
				dlg->close();
				return;
			}
			const auto read_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() - read_start).count();
			uwp_shader::launch19.read_ms = static_cast<u32>(read_ms);
			if constexpr (requires { m_storage.predictions().later_variant(u64{}); })
				link_order.prepare(entry_count, read_ms, [&](u64 token) { return m_storage.predictions().later_variant(token); });
			else
				link_order.prepare(entry_count, read_ms);
			dlg->set_limit(1, entry_count);
			const auto link_start = steady_clock::now();
#endif

			compile_shaders(nb_workers, unpacked, entry_count, dlg, skip_after, std::forward<Args>(args)...);
#ifdef RPCS3_UWP
			const auto link_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() - link_start).count();
			uwp_shader::launch19.link_ms = static_cast<u32>(link_ms);
			link_order.finish(link_ms);
			rsx_log.notice("UWP: shader link pass %u ms", link_ms);
			if constexpr (requires { m_storage.predictions(); })
			{
				auto& plan = m_storage.predictions();
				plan.finish_preload();
				if (plan.postponed)
					rsx_log.notice("UWP: deferred %u cold pipeline links for scene prediction", plan.postponed);
			}
#endif

			dlg->refresh();
			dlg->close();
		}

		void store(const pipeline_storage_type &pipeline, const RSXVertexProgram &vp, const RSXFragmentProgram &fp)
		{
			if (root_path.empty())
			{
				return;
			}

			if (vp.jump_table.size() > 32)
			{
				rsx_log.error("shaders_cache: vertex program has more than 32 jump addresses. Entry not saved to cache");
				return;
			}

			pipeline_data data = pack(pipeline, vp, fp);

#ifdef RPCS3_UWP
			if constexpr (requires { data.pipeline_properties.state.cs.pAttachments = nullptr; })
				data.pipeline_properties.state.cs.pAttachments = nullptr;
			if (descriptor_files.matches(data))
				return;
			// Only owned bytes cross threads. No backend, guest memory, shader
			// module or callback needs to stay alive while the device writes.
			writes.submit(data, fp.get_data(), fp.ucode_length, vp.data.data(), vp.data.size() * sizeof(u32));
#else
			std::string fp_name = root_path + "/raw/" + fmt::format("%llX.fp", data.fragment_program_hash);
			std::string vp_name = root_path + "/raw/" + fmt::format("%llX.vp", data.vertex_program_hash);

			// Writeback to cache either if file does not exist or it is invalid (unexpected size)
			// Note: fs::write_file is not atomic, if the process is terminated in the middle an empty file is created
			if (fs::stat_t s{}; !fs::get_stat(fp_name, s) || s.size != fp.ucode_length)
			{
				fs::write_file(fp_name, fs::rewrite, fp.get_data(), fp.ucode_length);
			}

			if (fs::stat_t s{}; !fs::get_stat(vp_name, s) || s.size != vp.data.size() * sizeof(u32))
			{
				fs::write_file(vp_name, fs::rewrite, vp.data);
			}

			fs::write_file(descriptor_path(data), fs::rewrite, &data, sizeof(data));
#endif
		}

		std::string descriptor_path(const pipeline_data& data) const
		{
			const u32 state_params[] =
			{
				data.vp_ctrl0,
				data.vp_ctrl1,
				data.fp_ctrl,
				data.vp_texture_dimensions,
				data.fp_texture_dimensions,
				data.fp_texcoord_control,
				data.fp_height,
				data.fp_pixel_layout,
				data.fp_lighting_flags,
				data.fp_shadow_textures,
				data.fp_redirected_textures,
				data.vp_multisampled_textures,
				data.fp_multisampled_textures,
				data.fp_mrt_count,
			};
#ifdef RPCS3_UWP
			// The live vertex program comparison also distinguishes jump targets.
			const usz state_hash = rpcs3::hash64(rpcs3::hash_array(state_params), rpcs3::hash_array(data.vp_jump_table));
#else
			const usz state_hash = rpcs3::hash_array(state_params);
#endif

			const std::string pipeline_file_name = fmt::format("%llX+%llX+%llX+%llX.bin", data.vertex_program_hash, data.fragment_program_hash, data.pipeline_storage_hash, state_hash);
			return root_path + "/pipelines/" + pipeline_class_name + "/" + version_prefix + "/" + pipeline_file_name;
		}

		RSXVertexProgram load_vp_raw(u64 program_hash) const
		{
			RSXVertexProgram vp = {};

			fs::file f(fmt::format("%s/raw/%llX.vp", root_path, program_hash));
			if (f) f.read(vp.data, f.size() / sizeof(u32));

			return vp;
		}

		RSXFragmentProgram load_fp_raw(u64 program_hash)
		{
			fs::file f(fmt::format("%s/raw/%llX.fp", root_path, program_hash));

			RSXFragmentProgram fp = {};

			const u32 size = fp.ucode_length = f ? ::size32(f) : 0;

			if (!size)
			{
				return fp;
			}

			auto buf = std::make_unique<u8[]>(size);
			fp.data = buf.get();
			f.read(buf.get(), size);
			fragment_program_data[fragment_program_data.push_begin()] = std::move(buf);
			return fp;
		}

		std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram> unpack(pipeline_data &data
#ifdef RPCS3_UWP
			, uwp_shader::preload* reads = nullptr
#endif
		)
		{
			std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram> result;
			auto& [pipeline, vp, fp] = result;

#ifdef RPCS3_UWP
			if (reads)
			{
				vp.data = reads->vertex.read(data.vertex_program_hash, [&]
				{
					return fs::file(fmt::format("%s/raw/%llX.vp", root_path, data.vertex_program_hash));
				});
				if (vp.data.empty())
					return result;

				// The entry owns its bytes through the link phase, after reads is gone.
				fp.data.local_storage = reads->fragment.read(data.fragment_program_hash, [&]
				{
					return fs::file(fmt::format("%s/raw/%llX.fp", root_path, data.fragment_program_hash));
				});
				fp.data.data_ptr = fp.data.local_storage.data();
				fp.ucode_length = ::size32(fp.data.local_storage);
			}
			else
#endif
			{
				vp = load_vp_raw(data.vertex_program_hash);
				fp = load_fp_raw(data.fragment_program_hash);
			}
			pipeline = data.pipeline_properties;

			vp.ctrl = data.vp_ctrl0;
			vp.output_mask = data.vp_ctrl1;
			vp.texture_state.texture_dimensions = data.vp_texture_dimensions;
			vp.texture_state.multisampled_textures = data.vp_multisampled_textures;
			vp.base_address = data.vp_base_address;
			vp.entry = data.vp_entry;

			pack_bitset<max_vertex_program_instructions>(vp.instruction_mask, data.vp_instruction_mask);

			for (u8 index = 0; index < 32; ++index)
			{
				const auto address = data.vp_jump_table[index];
				if (address == u16{umax})
				{
					// End of list marker
					break;
				}

				vp.jump_table.emplace(address);
			}

			fp.ctrl = data.fp_ctrl;
			fp.texture_state.texture_dimensions = data.fp_texture_dimensions;
			fp.texture_state.shadow_textures = data.fp_shadow_textures;
			fp.texture_state.redirected_textures = data.fp_redirected_textures;
			fp.texture_state.multisampled_textures = data.fp_multisampled_textures;
			fp.texcoord_control_mask = data.fp_texcoord_control;
			fp.two_sided_lighting = !!(data.fp_lighting_flags & 0x1);
			fp.mrt_buffers_count = data.fp_mrt_count;

			return result;
		}

		pipeline_data pack(const pipeline_storage_type &pipeline, const RSXVertexProgram &vp, const RSXFragmentProgram &fp)
		{
			pipeline_data data_block = {};
			data_block.pipeline_properties = pipeline;
			data_block.vertex_program_hash = m_storage.get_hash(vp);
			data_block.fragment_program_hash = m_storage.get_hash(fp);
			data_block.pipeline_storage_hash = m_storage.get_hash(pipeline);

			data_block.vp_ctrl0 = vp.ctrl;
			data_block.vp_ctrl1 = vp.output_mask;
			data_block.vp_texture_dimensions = vp.texture_state.texture_dimensions;
			data_block.vp_multisampled_textures = vp.texture_state.multisampled_textures;
			data_block.vp_base_address = vp.base_address;
			data_block.vp_entry = vp.entry;

			unpack_bitset<max_vertex_program_instructions>(vp.instruction_mask, data_block.vp_instruction_mask);

			u8 index = 0;
			while (index < 32)
			{
				if (!index && !vp.jump_table.empty())
				{
					for (auto& address : vp.jump_table)
					{
						::at32(data_block.vp_jump_table, index++) = static_cast<u16>(address);
					}
				}
				else
				{
					// End of list marker
					data_block.vp_jump_table[index] = u16{umax};
					break;
				}
			}

			data_block.fp_ctrl = fp.ctrl;
			data_block.fp_texture_dimensions = fp.texture_state.texture_dimensions;
			data_block.fp_texcoord_control = fp.texcoord_control_mask;
			data_block.fp_lighting_flags = u16(fp.two_sided_lighting);
			data_block.fp_shadow_textures = fp.texture_state.shadow_textures;
			data_block.fp_redirected_textures = fp.texture_state.redirected_textures;
			data_block.fp_multisampled_textures = fp.texture_state.multisampled_textures;
			data_block.fp_mrt_count = fp.mrt_buffers_count;

			return data_block;
		}
	};

	namespace vertex_cache
	{
		// A null vertex cache
		template <typename storage_type>
		class default_vertex_cache
		{
		public:
			virtual ~default_vertex_cache() = default;
			virtual const storage_type* find_vertex_range(u32 /*local_addr*/, u32 /*data_length*/) { return nullptr; }
			virtual void store_range(u32 /*local_addr*/, u32 /*data_length*/, u32 /*offset_in_heap*/) {}
			virtual void purge() {}
		};

		struct uploaded_range
		{
			uptr local_address;
			u32 offset_in_heap;
			u32 data_length;
			u64 fingerprint;
		};

		// A weak vertex cache with no data checks or memory range locks
		// Of limited use since contents are only guaranteed to be valid once per frame
		// Supports upto 1GiB block lengths if typed and full 4GiB otherwise.
		// Using a 1:1 hash-value with robin-hood is 2x faster than what we had before with std-map-of-arrays.
		class weak_vertex_cache : public default_vertex_cache<uploaded_range>
		{
			using storage_type = uploaded_range;

		private:
			rsx::unordered_map<uptr, storage_type> vertex_ranges;

			FORCE_INLINE u64 hash(u32 local_addr, u32 data_length) const
			{
				return u64(local_addr) | (u64(data_length) << 32);
			}

		public:

			const storage_type* find_vertex_range(u32 local_addr, u32 data_length) override
			{
				const auto key = hash(local_addr, data_length);
				const auto found = vertex_ranges.find(key);

				if (found == vertex_ranges.end())
				{
					return nullptr;
				}

				// Check if data in local_address changed vs what was stored in the vertex_cache
				if (auto sudo_ptr = vm::get_super_ptr<char>(local_addr);
					data_length >= 8 && found->second.fingerprint != *utils::bless<u64>(sudo_ptr))
				{
					vertex_ranges.erase(key);
					return nullptr;
				}

				return std::addressof(found->second);
			}

			void store_range(u32 local_addr, u32 data_length, u32 offset_in_heap) override
			{
				storage_type v = {};
				v.data_length = data_length;
				v.local_address = local_addr;
				v.offset_in_heap = offset_in_heap;

				if (auto sudo_ptr = vm::get_super_ptr<char>(local_addr); data_length >= 8)
				{
					v.fingerprint = *utils::bless<u64>(sudo_ptr);
				}

				const auto key = hash(local_addr, data_length);
				vertex_ranges[key] = v;
			}

			void purge() override
			{
				vertex_ranges.clear();
			}
		};
	}
}
