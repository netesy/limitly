#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>
#include <sanitizer/lsan_interface.h>

extern "C" {
uint64_t lymar_aot_call_enter();
void lymar_aot_call_leave();
uint64_t lymar_aot_region_current();
void lymar_aot_region_enter(uint64_t);
void lymar_aot_region_exit(uint64_t);
void lymar_aot_region_move(uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_alloc(uint64_t);
void lymar_aot_edge(uint64_t, uint64_t);
uint64_t lymar_aot_live_allocations();
void lymar_aot_reset();
uint64_t lymar_aot_ref_create(uint64_t, uint64_t);
uint64_t lymar_aot_ref_resolve(uint64_t, uint64_t);
uint64_t lymar_aot_ref_move(uint64_t, uint64_t, uint64_t);
void lymar_aot_ref_release(uint64_t);
uint64_t lymar_aot_ffi_pointer(uint64_t);
void lymar_aot_ffi_teardown();
void lymar_aot_mark_multithreaded();
}

static void store_edge(uint64_t address, uint64_t value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, 8);
    lymar_aot_edge(address, value);
}

static void scenario_slab_promotion() {
    lymar_aot_call_enter();
    lymar_aot_region_enter(10);
    auto owner = lymar_aot_alloc(64); // slab-backed
    lymar_aot_region_enter(11);
    auto child = lymar_aot_alloc(32); // slab-backed
    store_edge(owner, child);
    lymar_aot_region_exit(11); // child promoted to region 10 via owner edge
    assert(lymar_aot_live_allocations() >= 2);

    // Overwrite owner edge with nil and SMI; must not be treated as pointer.
    uint64_t nil_value = 2; // VAL_NIL
    std::memcpy(reinterpret_cast<void*>(owner), &nil_value, 8);
    lymar_aot_edge(owner, nil_value);
    uint64_t smi_value = (static_cast<uint64_t>(7) << 3) | 1ULL; // SMI 7
    std::memcpy(reinterpret_cast<void*>(owner + 8), &smi_value, 8);
    lymar_aot_edge(owner + 8, smi_value);

    // Allocate more slab-backed objects in the same region; rewind safety.
    for (int i = 0; i < 16; ++i) {
        auto scratch = lymar_aot_alloc(16);
        (void)scratch;
    }
    lymar_aot_region_exit(10);
    lymar_aot_call_leave();
    lymar_aot_reset();
    assert(lymar_aot_live_allocations() == 0);
    std::cout << "scenario_slab_promotion passed\n";
}

static void scenario_ffi_teardown_reset() {
    for (int iteration = 0; iteration < 8; ++iteration) {
        // Parent/original region stays live during teardown.
        lymar_aot_call_enter();
        lymar_aot_region_enter(77);
        auto ffi_obj = lymar_aot_alloc(16);
        uint64_t hdr[2] = {13, 0};
        std::memcpy(reinterpret_cast<void*>(ffi_obj), hdr, sizeof(hdr));
        (void)lymar_aot_ffi_pointer(ffi_obj);
        lymar_aot_ffi_teardown();
        lymar_aot_region_exit(77);
        lymar_aot_call_leave();
        assert(lymar_aot_live_allocations() == 0);
        lymar_aot_reset();
    }

    for (int iteration = 0; iteration < 8; ++iteration) {
        // Original region exits before teardown: must not throw or leave stale owner.
        lymar_aot_call_enter();
        lymar_aot_region_enter(78);
        auto dead_region_obj = lymar_aot_alloc(16);
        uint64_t dead_hdr[2] = {13, 0};
        std::memcpy(reinterpret_cast<void*>(dead_region_obj), dead_hdr, sizeof(dead_hdr));
        (void)lymar_aot_ffi_pointer(dead_region_obj);
        lymar_aot_region_exit(78);
        bool teardown_threw = false;
        try { lymar_aot_ffi_teardown(); } catch (...) { teardown_threw = true; }
        assert(!teardown_threw);
        lymar_aot_call_leave();
        lymar_aot_reset();
    }
    assert(lymar_aot_live_allocations() == 0);
    std::cout << "scenario_ffi_teardown_reset passed\n";
}

static void worker_body(int index) {
#ifdef __SANITIZE_ADDRESS__
    __lsan_disable();
#endif
    uint64_t region_id = 200 + static_cast<uint64_t>(index);
    lymar_aot_region_enter(region_id);
    auto owner = lymar_aot_alloc(64);
    auto child = lymar_aot_alloc(32);
    store_edge(owner, child);

    auto token = lymar_aot_ref_create(owner, 0);
    assert(lymar_aot_ref_resolve(token, 0) == owner);
    lymar_aot_region_move(owner, 0, 0); // promote to permanent region
    assert(lymar_aot_ref_resolve(token, 0) == owner);

    auto moved = lymar_aot_ref_move(token, 0, 0);
    (void)moved;
    lymar_aot_ref_release(token);

    lymar_aot_region_exit(region_id);
}

static void scenario_worker_threads() {
    lymar_aot_mark_multithreaded();
    const int worker_count = 4;
    std::vector<std::thread> workers;
    for (int i = 0; i < worker_count; ++i) {
        workers.emplace_back(worker_body, i);
    }
    for (auto& worker : workers) worker.join();
    lymar_aot_reset();
    assert(lymar_aot_live_allocations() == 0);
    std::cout << "scenario_worker_threads passed\n";
}

int main() {
    scenario_slab_promotion();
    scenario_ffi_teardown_reset();
    scenario_worker_threads();
    std::cout << "AOT sanitizer stress passed\n";
    return 0;
}
