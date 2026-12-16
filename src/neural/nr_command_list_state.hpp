#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <safetyhook.hpp>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace DlssNr {

// Saves and restores a game's ID3D12GraphicsCommandList compute/descriptor-heap
// bindings across OFXR Neural Rendering work. Engines with a CPU-side command
// list state cache (such as RE Engine in RE9) rely on NGX preserving the bound
// compute root signature and descriptor heaps; leaving OFXR's 1-parameter NR
// codec root signature bound causes subsequent SetComputeRootDescriptorTable(n)
// calls to dereference a null parameter entry inside nvwgf2umx.dll.
class CommandListStateTracker {
  public:
    enum class RootArgKind : std::uint8_t {
        none = 0,
        descriptor_table,
        cbv,
        srv,
        uav,
        constants32
    };

    struct RootArg {
        RootArgKind kind = RootArgKind::none;
        std::uint64_t gpu_value = 0;
        std::uint64_t constant_mask = 0;
        std::array<std::uint32_t, 64> constants;
    };

    struct Snapshot {
        UINT heap_count = 0;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, 2> heaps{};
        Microsoft::WRL::ComPtr<ID3D12RootSignature> compute_root_sig;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> graphics_root_sig;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_state;
        std::uint64_t valid_root_args = 0;
        std::array<RootArg, 64> root_args;

        void reset_fast() noexcept {
            heap_count = 0;
            heaps[0].Reset();
            heaps[1].Reset();
            compute_root_sig.Reset();
            graphics_root_sig.Reset();
            pipeline_state.Reset();
            valid_root_args = 0;
        }

        void copy_active_from(const Snapshot& src) noexcept {
            heap_count = src.heap_count;
            heaps[0] = src.heaps[0];
            heaps[1] = src.heaps[1];
            compute_root_sig = src.compute_root_sig;
            graphics_root_sig = src.graphics_root_sig;
            pipeline_state = src.pipeline_state;
            valid_root_args = src.valid_root_args;
            std::uint64_t m = valid_root_args;
            for (UINT i = 0; m != 0 && i < 64; ++i, m >>= 1) {
                if ((m & 1ull) == 0) continue;
                const auto& sa = src.root_args[i];
                auto& da = root_args[i];
                da.kind = sa.kind;
                da.gpu_value = sa.gpu_value;
                da.constant_mask = sa.constant_mask;
                if (sa.kind == RootArgKind::constants32) {
                    std::uint64_t cm = sa.constant_mask;
                    for (UINT j = 0; cm != 0 && j < 64; ++j, cm >>= 1) {
                        if (cm & 1ull) da.constants[j] = sa.constants[j];
                    }
                }
            }
        }
    };

    struct DirtyFlags {
        bool heaps = false;
        bool compute_root_sig = false;
        bool graphics_root_sig = false;
        bool pipeline_state = false;
        bool compute_root_args = false;
    };

    struct RestoreSummary {
        bool restored = false;
        UINT heaps = 0;
        bool compute_rs = false;
        bool graphics_rs = false;
        bool pso = false;
        unsigned root_args = 0;
    };

    static CommandListStateTracker& instance() {
        static auto* tracker = new CommandListStateTracker();
        return *tracker;
    }

    void set_tracking_enabled(bool enabled) noexcept {
        const bool was = tracking_enabled_.exchange(enabled, std::memory_order_acq_rel);
        if (enabled && !was) {
            warmup_deadline_ms_.store(GetTickCount64() + 100ull, std::memory_order_release);
            needs_warmup_.store(true, std::memory_order_release);
        } else if (!enabled && was) {
            needs_warmup_.store(false, std::memory_order_release);
            clear_all();
        }
    }

    bool tracking_enabled() const noexcept {
        return tracking_enabled_.load(std::memory_order_acquire);
    }

    // Returns true when hooks are active and at least one command-list boundary
    // has passed since tracking was enabled (or the 100 ms fallback elapsed).
    // On a hot-toggle from OFF -> ON, installs hooks lazily and asks the caller
    // to defer by one frame so the first modified command list is tracked from Reset.
    bool ensure_ready(ID3D12GraphicsCommandList* native_list) noexcept {
        if (!tracking_enabled_.load(std::memory_order_acquire)) {
            set_tracking_enabled(true);
        }
        const bool mid_session = had_disabled_observe_.load(std::memory_order_acquire);
        const bool was_installed = installed_.load(std::memory_order_acquire);
        if (!was_installed && native_list) {
            observe(native_list);
            if (mid_session) return false; // hot-toggle mid-recording; let next frame record cleanly
        }
        if (mid_session && needs_warmup_.load(std::memory_order_acquire)) {
            if (GetTickCount64() < warmup_deadline_ms_.load(std::memory_order_acquire))
                return false;
            needs_warmup_.store(false, std::memory_order_release);
        }
        return true;
    }

    void note_disabled_observe() noexcept {
        if (!had_disabled_observe_.load(std::memory_order_relaxed))
            had_disabled_observe_.store(true, std::memory_order_release);
    }

    // Idempotent, safe to call on every observed direct command list.
    // Returns the bitmask of installed vtable hooks (0 when tracking is disabled).
    std::uint32_t observe(ID3D12GraphicsCommandList* native_list) noexcept {
        if (!native_list || !tracking_enabled_.load(std::memory_order_acquire))
            return hook_mask_.load(std::memory_order_acquire);
        if (installed_.load(std::memory_order_acquire))
            return hook_mask_.load(std::memory_order_acquire);

        std::scoped_lock lock(install_mutex_);
        if (installed_.load(std::memory_order_acquire))
            return hook_mask_.load(std::memory_order_acquire);

        auto** vtable = *reinterpret_cast<void***>(native_list);
        if (!vtable) return 0;

        std::uint32_t mask = 0;
        auto install_slot = [&](unsigned bit, int slot, SafetyHookInline& hook, void* detour, auto& orig) {
            if (hook) {
                mask |= (1u << bit);
                return;
            }
            void* target = vtable[slot];
            if (!target) return;
            for (void* existing : hooked_addresses_) {
                if (existing == target) return;
            }
            auto created = safetyhook::create_inline(target, detour, SafetyHookInline::StartDisabled);
            if (!created) return;
            orig = created.original<std::remove_reference_t<decltype(orig)>>();
            if (created.enable()) {
                hook = std::move(created);
                hooked_addresses_.push_back(target);
                mask |= (1u << bit);
            }
        };

        // ID3D12GraphicsCommandList vtable slots (verified against Windows SDK d3d12.h):
        //  9: Close
        // 11: ClearState
        // 25: SetPipelineState
        // 28: SetDescriptorHeaps
        // 29: SetComputeRootSignature
        // 30: SetGraphicsRootSignature
        // 31: SetComputeRootDescriptorTable
        // 33: SetComputeRoot32BitConstant
        // 35: SetComputeRoot32BitConstants
        // 37: SetComputeRootConstantBufferView
        // 39: SetComputeRootShaderResourceView
        // 41: SetComputeRootUnorderedAccessView
        install_slot(0,  9,  close_hook_,      reinterpret_cast<void*>(&detour_close),              orig_close_);
        install_slot(1,  11, clear_hook_,      reinterpret_cast<void*>(&detour_clear_state),        orig_clear_state_);
        install_slot(2,  25, pso_hook_,        reinterpret_cast<void*>(&detour_set_pso),            orig_set_pso_);
        install_slot(3,  28, heaps_hook_,      reinterpret_cast<void*>(&detour_set_heaps),          orig_set_heaps_);
        install_slot(4,  29, comp_rs_hook_,    reinterpret_cast<void*>(&detour_set_compute_rs),     orig_set_compute_rs_);
        install_slot(5,  30, gfx_rs_hook_,     reinterpret_cast<void*>(&detour_set_graphics_rs),    orig_set_graphics_rs_);
        install_slot(6,  31, comp_tbl_hook_,   reinterpret_cast<void*>(&detour_set_compute_table),  orig_set_compute_table_);
        install_slot(7,  33, comp_c1_hook_,    reinterpret_cast<void*>(&detour_set_compute_const),  orig_set_compute_const_);
        install_slot(8,  35, comp_cn_hook_,    reinterpret_cast<void*>(&detour_set_compute_consts), orig_set_compute_consts_);
        install_slot(9,  37, comp_cbv_hook_,   reinterpret_cast<void*>(&detour_set_compute_cbv),    orig_set_compute_cbv_);
        install_slot(10, 39, comp_srv_hook_,   reinterpret_cast<void*>(&detour_set_compute_srv),    orig_set_compute_srv_);
        install_slot(11, 41, comp_uav_hook_,   reinterpret_cast<void*>(&detour_set_compute_uav),    orig_set_compute_uav_);

        hook_mask_.store(mask, std::memory_order_release);
        installed_.store(true, std::memory_order_release);
        return mask;
    }

    std::uint32_t hook_mask() const noexcept {
        return hook_mask_.load(std::memory_order_acquire);
    }

    void on_reset(ID3D12GraphicsCommandList* native_list, ID3D12PipelineState* initial_pso) noexcept {
        if (!native_list || suppress_depth_ > 0 || !tracking_enabled_.load(std::memory_order_relaxed)) return;
        if (needs_warmup_.load(std::memory_order_relaxed))
            needs_warmup_.store(false, std::memory_order_release);
        auto& shard = shard_for(native_list);
        AcquireSRWLockExclusive(&shard.lock);
        if (initial_pso) {
            auto& st = shard.find_or_create(native_list);
            st.reset_fast();
            st.pipeline_state = initial_pso;
        } else {
            shard.erase(native_list);
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    void on_close(ID3D12GraphicsCommandList* native_list) noexcept {
        if (!native_list || !tracking_enabled_.load(std::memory_order_relaxed)) return;
        if (needs_warmup_.load(std::memory_order_relaxed))
            needs_warmup_.store(false, std::memory_order_release);
        auto& shard = shard_for(native_list);
        AcquireSRWLockExclusive(&shard.lock);
        shard.erase(native_list);
        ReleaseSRWLockExclusive(&shard.lock);
    }

    void clear_all() noexcept {
        for (auto& shard : shards_) {
            AcquireSRWLockExclusive(&shard.lock);
            for (auto& e : shard.entries) {
                if (e.state) {
                    e.state->reset_fast();
                    if (shard.free_pool.size() < kMaxEntriesPerShard)
                        shard.free_pool.push_back(std::move(e.state));
                }
            }
            shard.entries.clear();
            ReleaseSRWLockExclusive(&shard.lock);
        }
    }

    void snapshot_into(ID3D12GraphicsCommandList* native_list, Snapshot& out) noexcept {
        out.reset_fast();
        if (!native_list || !tracking_enabled_.load(std::memory_order_acquire)) return;
        auto& shard = shard_for(native_list);
        AcquireSRWLockShared(&shard.lock);
        for (const auto& entry : shard.entries) {
            if (entry.list == native_list && entry.state) {
                out.copy_active_from(*entry.state);
                break;
            }
        }
        ReleaseSRWLockShared(&shard.lock);
    }

    class Scope {
      public:
        Scope(ID3D12GraphicsCommandList* invoke_list,
              ID3D12GraphicsCommandList* native_list,
              RestoreSummary* summary = nullptr) noexcept
            : invoke_list_(invoke_list), summary_(summary) {
            auto& tracker = CommandListStateTracker::instance();
            tracker.observe(native_list);
            tracker.snapshot_into(native_list, saved_);
            prev_dirty_ = active_dirty_;
            active_dirty_ = &dirty_;
            ++suppress_depth_;
        }

        ~Scope() noexcept {
            RestoreSummary result{};
            if (invoke_list_) {
                const bool restore_heaps = dirty_.heaps && saved_.heap_count > 0;
                if (restore_heaps) {
                    ID3D12DescriptorHeap* heaps[2] = {
                        saved_.heaps[0].Get(),
                        saved_.heaps[1].Get()
                    };
                    invoke_list_->SetDescriptorHeaps(saved_.heap_count, heaps);
                    result.heaps = saved_.heap_count;
                    result.restored = true;
                }

                const bool need_compute =
                    (dirty_.compute_root_sig || dirty_.compute_root_args) &&
                    saved_.compute_root_sig != nullptr;
                if (need_compute) {
                    if (dirty_.compute_root_sig) {
                        invoke_list_->SetComputeRootSignature(saved_.compute_root_sig.Get());
                        result.compute_rs = true;
                        result.restored = true;
                    }
                    // Only replay descriptor tables if we also know the matching heaps are bound.
                    const bool heaps_valid = !dirty_.heaps || saved_.heap_count > 0;
                    std::uint64_t mask = saved_.valid_root_args;
                    for (UINT idx = 0; mask != 0 && idx < 64; ++idx, mask >>= 1) {
                        if ((mask & 1ull) == 0) continue;
                        const auto& arg = saved_.root_args[idx];
                        switch (arg.kind) {
                        case RootArgKind::descriptor_table:
                            if (heaps_valid) {
                                invoke_list_->SetComputeRootDescriptorTable(
                                    idx, D3D12_GPU_DESCRIPTOR_HANDLE{arg.gpu_value});
                                ++result.root_args;
                                result.restored = true;
                            }
                            break;
                        case RootArgKind::cbv:
                            invoke_list_->SetComputeRootConstantBufferView(idx, arg.gpu_value);
                            ++result.root_args;
                            result.restored = true;
                            break;
                        case RootArgKind::srv:
                            invoke_list_->SetComputeRootShaderResourceView(idx, arg.gpu_value);
                            ++result.root_args;
                            result.restored = true;
                            break;
                        case RootArgKind::uav:
                            invoke_list_->SetComputeRootUnorderedAccessView(idx, arg.gpu_value);
                            ++result.root_args;
                            result.restored = true;
                            break;
                        case RootArgKind::constants32: {
                            std::uint64_t cm = arg.constant_mask;
                            UINT pos = 0;
                            while (pos < 64 && cm != 0) {
                                while (pos < 64 && ((cm >> pos) & 1ull) == 0) ++pos;
                                if (pos >= 64) break;
                                UINT end = pos;
                                while (end < 64 && ((cm >> end) & 1ull) != 0) ++end;
                                invoke_list_->SetComputeRoot32BitConstants(
                                    idx, end - pos, &arg.constants[pos], pos);
                                ++result.root_args;
                                result.restored = true;
                                pos = end;
                            }
                            break;
                        }
                        default:
                            break;
                        }
                    }
                }

                if (dirty_.graphics_root_sig && saved_.graphics_root_sig != nullptr) {
                    invoke_list_->SetGraphicsRootSignature(saved_.graphics_root_sig.Get());
                    result.graphics_rs = true;
                    result.restored = true;
                }

                if (dirty_.pipeline_state && saved_.pipeline_state != nullptr) {
                    invoke_list_->SetPipelineState(saved_.pipeline_state.Get());
                    result.pso = true;
                    result.restored = true;
                }
            }
            if (summary_) *summary_ = result;
            --suppress_depth_;
            active_dirty_ = prev_dirty_;
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

      private:
        ID3D12GraphicsCommandList* invoke_list_ = nullptr;
        RestoreSummary* summary_ = nullptr;
        Snapshot saved_{};
        DirtyFlags dirty_{};
        DirtyFlags* prev_dirty_ = nullptr;
    };

  private:
    static constexpr std::size_t kShards = 64;
    static constexpr std::size_t kMaxEntriesPerShard = 32;

    struct Entry {
        ID3D12GraphicsCommandList* list = nullptr;
        std::unique_ptr<Snapshot> state;
    };

    struct Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::vector<Entry> entries;
        std::vector<std::unique_ptr<Snapshot>> free_pool;

        Snapshot& find_or_create(ID3D12GraphicsCommandList* list) {
            for (auto& e : entries) {
                if (e.list == list) return *e.state;
            }
            std::unique_ptr<Snapshot> snap;
            if (entries.size() >= kMaxEntriesPerShard) {
                snap = std::move(entries[0].state);
                entries[0] = std::move(entries.back());
                entries.pop_back();
            } else if (!free_pool.empty()) {
                snap = std::move(free_pool.back());
                free_pool.pop_back();
            } else {
                snap = std::make_unique<Snapshot>();
            }
            snap->reset_fast();
            entries.push_back(Entry{list, std::move(snap)});
            return *entries.back().state;
        }

        void erase(ID3D12GraphicsCommandList* list) {
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->list == list) {
                    if (it->state) {
                        it->state->reset_fast();
                        if (free_pool.size() < kMaxEntriesPerShard)
                            free_pool.push_back(std::move(it->state));
                    }
                    if (it + 1 != entries.end()) *it = std::move(entries.back());
                    entries.pop_back();
                    return;
                }
            }
        }
    };

    Shard& shard_for(ID3D12GraphicsCommandList* list) noexcept {
        const auto ptr = reinterpret_cast<std::uintptr_t>(list);
        return shards_[((ptr >> 6) ^ (ptr >> 13)) & (kShards - 1)];
    }

    using PFN_Close = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
    using PFN_ClearState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
    using PFN_SetPso = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
    using PFN_SetHeaps = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
    using PFN_SetRootSig = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
    using PFN_SetRootTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    using PFN_SetRootConst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    using PFN_SetRootConsts = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
    using PFN_SetRootAddr = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);

    static HRESULT STDMETHODCALLTYPE detour_close(ID3D12GraphicsCommandList* self) {
        auto& t = instance();
        const HRESULT hr = t.orig_close_(self);
        if (suppress_depth_ == 0 && t.tracking_enabled_.load(std::memory_order_relaxed)) t.on_close(self);
        return hr;
    }

    static void STDMETHODCALLTYPE detour_clear_state(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pso) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) {
                active_dirty_->heaps = true;
                active_dirty_->compute_root_sig = true;
                active_dirty_->graphics_root_sig = true;
                active_dirty_->pipeline_state = true;
                active_dirty_->compute_root_args = true;
            }
        } else if (self && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            t.on_reset(self, pso);
        }
        t.orig_clear_state_(self, pso);
    }

    static void STDMETHODCALLTYPE detour_set_pso(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pso) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->pipeline_state = true;
        } else if (self && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            shard.find_or_create(self).pipeline_state = pso;
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_pso_(self, pso);
    }

    static void STDMETHODCALLTYPE detour_set_heaps(ID3D12GraphicsCommandList* self, UINT count,
                                                   ID3D12DescriptorHeap* const* heaps) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->heaps = true;
        } else if (self && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            const UINT clamped = (heaps && count > 0) ? (count > 2 ? 2u : count) : 0u;
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            st.heap_count = clamped;
            st.heaps[0] = clamped >= 1 ? heaps[0] : nullptr;
            st.heaps[1] = clamped >= 2 ? heaps[1] : nullptr;
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_heaps_(self, count, heaps);
    }

    static void STDMETHODCALLTYPE detour_set_compute_rs(ID3D12GraphicsCommandList* self, ID3D12RootSignature* rs) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_sig = true;
        } else if (self && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            if (st.compute_root_sig.Get() != rs) {
                st.compute_root_sig = rs;
                st.valid_root_args = 0;
            }
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_rs_(self, rs);
    }

    static void STDMETHODCALLTYPE detour_set_graphics_rs(ID3D12GraphicsCommandList* self, ID3D12RootSignature* rs) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->graphics_root_sig = true;
        } else if (self && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            shard.find_or_create(self).graphics_root_sig = rs;
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_graphics_rs_(self, rs);
    }

    static void STDMETHODCALLTYPE detour_set_compute_table(ID3D12GraphicsCommandList* self, UINT idx,
                                                           D3D12_GPU_DESCRIPTOR_HANDLE handle) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            arg.kind = RootArgKind::descriptor_table;
            arg.gpu_value = handle.ptr;
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_table_(self, idx, handle);
    }

    static void STDMETHODCALLTYPE detour_set_compute_const(ID3D12GraphicsCommandList* self, UINT idx,
                                                           UINT src_data, UINT dest_offset) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && dest_offset < 64 && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            if ((st.valid_root_args & (1ull << idx)) == 0 || arg.kind != RootArgKind::constants32) {
                arg.kind = RootArgKind::constants32;
                arg.constant_mask = 0;
            }
            arg.constants[dest_offset] = src_data;
            arg.constant_mask |= (1ull << dest_offset);
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_const_(self, idx, src_data, dest_offset);
    }

    static void STDMETHODCALLTYPE detour_set_compute_consts(ID3D12GraphicsCommandList* self, UINT idx,
                                                            UINT num_values, const void* src_data, UINT dest_offset) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && src_data && num_values > 0 && dest_offset < 64 &&
                   t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            if ((st.valid_root_args & (1ull << idx)) == 0 || arg.kind != RootArgKind::constants32) {
                arg.kind = RootArgKind::constants32;
                arg.constant_mask = 0;
            }
            const auto* words = static_cast<const std::uint32_t*>(src_data);
            const UINT count = (std::min)(num_values, 64u - dest_offset);
            for (UINT i = 0; i < count; ++i) {
                arg.constants[dest_offset + i] = words[i];
                arg.constant_mask |= (1ull << (dest_offset + i));
            }
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_consts_(self, idx, num_values, src_data, dest_offset);
    }

    static void STDMETHODCALLTYPE detour_set_compute_cbv(ID3D12GraphicsCommandList* self, UINT idx,
                                                         D3D12_GPU_VIRTUAL_ADDRESS addr) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            arg.kind = RootArgKind::cbv;
            arg.gpu_value = addr;
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_cbv_(self, idx, addr);
    }

    static void STDMETHODCALLTYPE detour_set_compute_srv(ID3D12GraphicsCommandList* self, UINT idx,
                                                         D3D12_GPU_VIRTUAL_ADDRESS addr) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            arg.kind = RootArgKind::srv;
            arg.gpu_value = addr;
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_srv_(self, idx, addr);
    }

    static void STDMETHODCALLTYPE detour_set_compute_uav(ID3D12GraphicsCommandList* self, UINT idx,
                                                         D3D12_GPU_VIRTUAL_ADDRESS addr) {
        auto& t = instance();
        if (suppress_depth_ > 0) {
            if (active_dirty_) active_dirty_->compute_root_args = true;
        } else if (self && idx < 64 && t.tracking_enabled_.load(std::memory_order_relaxed)) {
            auto& shard = t.shard_for(self);
            AcquireSRWLockExclusive(&shard.lock);
            auto& st = shard.find_or_create(self);
            auto& arg = st.root_args[idx];
            arg.kind = RootArgKind::uav;
            arg.gpu_value = addr;
            st.valid_root_args |= (1ull << idx);
            ReleaseSRWLockExclusive(&shard.lock);
        }
        t.orig_set_compute_uav_(self, idx, addr);
    }

    std::mutex install_mutex_;
    std::atomic_bool tracking_enabled_{false};
    std::atomic_bool had_disabled_observe_{false};
    std::atomic_bool needs_warmup_{false};
    std::atomic_uint64_t warmup_deadline_ms_{0};
    std::atomic_bool installed_{false};
    std::atomic_uint32_t hook_mask_{0};
    std::vector<void*> hooked_addresses_;
    std::array<Shard, kShards> shards_{};

    SafetyHookInline close_hook_, clear_hook_, pso_hook_, heaps_hook_;
    SafetyHookInline comp_rs_hook_, gfx_rs_hook_;
    SafetyHookInline comp_tbl_hook_, comp_c1_hook_, comp_cn_hook_;
    SafetyHookInline comp_cbv_hook_, comp_srv_hook_, comp_uav_hook_;

    PFN_Close orig_close_{};
    PFN_ClearState orig_clear_state_{};
    PFN_SetPso orig_set_pso_{};
    PFN_SetHeaps orig_set_heaps_{};
    PFN_SetRootSig orig_set_compute_rs_{};
    PFN_SetRootSig orig_set_graphics_rs_{};
    PFN_SetRootTable orig_set_compute_table_{};
    PFN_SetRootConst orig_set_compute_const_{};
    PFN_SetRootConsts orig_set_compute_consts_{};
    PFN_SetRootAddr orig_set_compute_cbv_{};
    PFN_SetRootAddr orig_set_compute_srv_{};
    PFN_SetRootAddr orig_set_compute_uav_{};

    static inline thread_local unsigned suppress_depth_ = 0;
    static inline thread_local DirtyFlags* active_dirty_ = nullptr;
};

} // namespace DlssNr
