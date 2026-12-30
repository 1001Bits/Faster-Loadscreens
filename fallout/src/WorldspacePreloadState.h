#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace VRLoadingScreens::Policy
{
    enum class WorldspacePreparation
    {
        kReady,
        kInitialized,
        kIncomplete,
        kCapacityReached,
        kLifetimeMismatch
    };

    // These are form-lifetime leases, not submission-lifetime leases. A void
    // PreloadWorld return, loading-menu close, or plugin queue flush does not
    // mean the engine's cell-loader tasks have finished. Only native ClearData
    // may retire a lease. Maps and scene objects always remain engine-owned.
    // Synchronization and native calls belong to the caller/backend.
    template <class World, class Graph, std::size_t Capacity = 128>
    class PreparedWorldspaces
    {
    public:
        template <class Backend>
        [[nodiscard]] WorldspacePreparation Prepare(World* a_world, Backend& a_backend)
        {
            if (!a_world) {
                return WorldspacePreparation::kIncomplete;
            }
            if (const auto* lease = Find(a_world)) {
                return a_backend.Ready(a_world) &&
                        a_backend.GraphOf(a_world) == lease->graph ?
                    WorldspacePreparation::kReady :
                    WorldspacePreparation::kLifetimeMismatch;
            }
            Lease* available = nullptr;
            for (auto& lease : leases) {
                if (!lease.world) {
                    available = &lease;
                    break;
                }
            }
            // Reject before allocating any native resources when our bounded
            // registry cannot guarantee their lifetime.
            if (!available) {
                return WorldspacePreparation::kCapacityReached;
            }
            const bool initialized = !a_backend.Ready(a_world);
            if (initialized) {
                a_backend.InitializeDetached(a_world);
            }
            if (!a_backend.Ready(a_world)) {
                return WorldspacePreparation::kIncomplete;
            }
            auto* graph = a_backend.GraphOf(a_world);
            a_backend.Retain(graph);
            *available = { a_world, graph };
            return initialized ? WorldspacePreparation::kInitialized :
                WorldspacePreparation::kReady;
        }

        template <class Backend>
        void OnNativeWorldSelection(World* a_world, Backend& a_backend) const
        {
            if (const auto* lease = Find(a_world);
                lease && a_backend.Ready(a_world) &&
                a_backend.GraphOf(a_world) == lease->graph) {
                a_backend.AttachToScene(a_world);
            }
        }

        template <class Backend>
        bool BeforeNativeClearData(World* a_world, Backend& a_backend)
        {
            for (auto& lease : leases) {
                if (lease.world == a_world && a_world) {
                    const auto retired = std::exchange(lease, {});
                    // Drop only our additional graph reference. ClearData then
                    // performs the native graph/node/map teardown itself.
                    a_backend.Release(retired.graph);
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::size_t Size() const noexcept
        {
            std::size_t count = 0;
            for (const auto& lease : leases) {
                count += lease.world != nullptr;
            }
            return count;
        }

    private:
        struct Lease { World* world{}; Graph* graph{}; };
        [[nodiscard]] const Lease* Find(World* a_world) const noexcept
        {
            for (const auto& lease : leases) {
                if (lease.world == a_world && a_world) {
                    return &lease;
                }
            }
            return nullptr;
        }
        // Trivial pointer storage deliberately performs no engine calls during
        // DLL/static destruction, when Fallout's allocators may already be gone.
        std::array<Lease, Capacity> leases{};
    };

    // A failed preparation does not recover until native state changes, and
    // kIncomplete re-runs the native initializer on every attempt. Defer each
    // failed world for a backoff window and report a world's result only when
    // it differs from the last one recorded for that world. Pure bookkeeping:
    // the caller owns the clock and the lock.
    template <class World, std::size_t Capacity = 16>
    class PreparationBackoff
    {
    public:
        [[nodiscard]] bool Deferred(World* a_world, std::uint64_t a_nowMs) const noexcept
        {
            const auto* entry = Find(a_world);
            return entry && a_nowMs < entry->retryAtMs;
        }

        // Returns true when this result is a change worth reporting: a first
        // or different failure, or the first success after a failure.
        [[nodiscard]] bool Record(World* a_world, WorldspacePreparation a_result,
            std::uint64_t a_nowMs, std::uint64_t a_backoffMs) noexcept
        {
            if (!a_world) {
                return false;
            }
            auto* entry = Find(a_world);
            const bool ready = a_result == WorldspacePreparation::kReady ||
                a_result == WorldspacePreparation::kInitialized;
            if (ready) {
                if (!entry) {
                    return false;
                }
                *entry = {};
                return true;
            }
            const bool changed = !entry || entry->result != a_result;
            if (!entry) {
                entry = &entries[0];
                for (auto& candidate : entries) {
                    if (!candidate.world) {
                        entry = &candidate;
                        break;
                    }
                    if (candidate.retryAtMs < entry->retryAtMs) {
                        entry = &candidate;
                    }
                }
            }
            *entry = { a_world, a_result, a_nowMs + a_backoffMs };
            return changed;
        }

        void Forget(World* a_world) noexcept
        {
            if (auto* entry = Find(a_world)) {
                *entry = {};
            }
        }

        void Clear() noexcept { entries = {}; }

    private:
        struct Entry
        {
            World* world{};
            WorldspacePreparation result{};
            std::uint64_t retryAtMs{};
        };
        [[nodiscard]] Entry* Find(World* a_world) noexcept
        {
            for (auto& entry : entries) {
                if (entry.world == a_world && a_world) {
                    return &entry;
                }
            }
            return nullptr;
        }
        [[nodiscard]] const Entry* Find(World* a_world) const noexcept
        {
            for (const auto& entry : entries) {
                if (entry.world == a_world && a_world) {
                    return &entry;
                }
            }
            return nullptr;
        }
        std::array<Entry, Capacity> entries{};
    };
}
