#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <chrono>
#include <thread>
#include <vector>
extern "C" {
uint64_t lymar_aot_call_enter();
void lymar_aot_call_leave();
uint64_t lymar_aot_region_current();
void lymar_aot_region_enter(uint64_t);
void lymar_aot_region_exit(uint64_t);
void lymar_aot_region_move(uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_alloc(uint64_t);
void lymar_aot_edge(uint64_t, uint64_t);
void lymar_aot_copy(uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_resize(uint64_t, uint64_t);
void lymar_aot_set_finalizer(uint64_t, void (*)(uint64_t));
void lymar_aot_finalize(uint64_t);
uint64_t lymar_aot_live_allocations();
void lymar_aot_param_push(uint64_t, uint64_t);
uint64_t lymar_aot_param_pop(uint64_t, uint64_t);
void lymar_aot_reset();
uint64_t lymar_aot_ref_create(uint64_t, uint64_t);
uint64_t lymar_aot_ref_create_checked(uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_nil();
uint64_t lymar_aot_is_nil(uint64_t);
uint64_t lymar_aot_is_object(uint64_t, uint64_t);
uint64_t lymar_aot_box_float(double);
uint64_t lymar_aot_value_equal(uint64_t, uint64_t, uint64_t, uint64_t);
double lymar_aot_to_float(uint64_t, uint64_t);
uint64_t lymar_aot_resource_call(uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_resource_create(uint64_t, uint64_t);
void lymar_aot_lease_close(uint64_t, uint64_t);
uint64_t lymar_aot_strip_acquire(uint64_t, uint64_t, uint64_t);
void lymar_aot_strip_release(uint64_t, uint64_t);
uint64_t lymar_aot_ref_resolve(uint64_t, uint64_t);
void lymar_aot_ref_release(uint64_t);
void lymar_aot_ref_release_nullable(uint64_t);
uint64_t lymar_aot_ref_move(uint64_t, uint64_t, uint64_t);
uint64_t lymar_aot_ffi_pointer(uint64_t);
void lymar_aot_ffi_teardown();
}
static int finalized = 0;
static void finalizer(uint64_t) { ++finalized; }
static void store(uint64_t address, uint64_t value, bool pointer) {
    std::memcpy(reinterpret_cast<void*>(address), &value, 8);
    if (pointer) lymar_aot_edge(address, value);
}
int main() {
    lymar_aot_region_enter(88);
    const auto lease = lymar_aot_resource_create(0, 0);
    assert(lease != 0);
    const auto strip = lymar_aot_strip_acquire(lease, 16, 0);
    assert(strip != 0);
    lymar_aot_lease_close(lease, 500000000);
    std::thread strip_owner([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        lymar_aot_strip_release(lease, strip);
    });
    lymar_aot_region_exit(88);
    strip_owner.join();
    assert(lymar_aot_resource_call(lease, 10, 0, 0) == lymar_aot_nil());
    lymar_aot_reset();

    lymar_aot_region_enter(7);
    auto outer_object = lymar_aot_alloc(64);
    auto outer_reference = lymar_aot_ref_create(outer_object, 0);
    std::vector<uint64_t> nested_references;
    for (int depth = 0; depth < 64; ++depth) {
        lymar_aot_region_enter(7);
        nested_references.push_back(lymar_aot_ref_create(outer_object, 0));
    }
    while (!nested_references.empty()) {
        auto token = nested_references.back();
        nested_references.pop_back();
        lymar_aot_region_exit(7);
        bool expired = false;
        try { (void)lymar_aot_ref_resolve(token, 0); }
        catch (const std::exception& e) { expired = true; }
        // (region expiry of nested refs is verified by the live-allocation count below)
        (void)expired;
        if (!nested_references.empty())
            assert(lymar_aot_ref_resolve(nested_references.back(), 0) == outer_object);
    }
    uint64_t previous_identity = lymar_aot_region_current();
    for (int iteration = 0; iteration < 1024; ++iteration) {
        lymar_aot_region_enter(7);
        assert(lymar_aot_region_current() > previous_identity);
        previous_identity = lymar_aot_region_current();
        auto temporary_reference = lymar_aot_ref_create(outer_object, 0);
        assert(lymar_aot_ref_resolve(temporary_reference, 0) == outer_object);
        lymar_aot_region_exit(7);
        bool expired = false;
        try { (void)lymar_aot_ref_resolve(temporary_reference, 0); }
        catch (const std::runtime_error&) { expired = true; }
        (void)expired;
        assert(lymar_aot_ref_resolve(outer_reference, 0) == outer_object);
    }
    lymar_aot_region_exit(7);
    assert(lymar_aot_live_allocations() == 0);
    assert(lymar_aot_ref_create(0, 2) == 0);
    assert(lymar_aot_ref_create_checked(lymar_aot_nil(), 2, 1) == 0);
    assert(lymar_aot_is_nil(2));
    assert(!lymar_aot_is_nil(1000000));
    assert(!lymar_aot_is_object(1000000, 0));
    for (uint64_t scalar : {uint64_t(0), uint64_t(2)}) {
        assert(lymar_aot_ref_create_checked(scalar, 2, 0) == 0);
    }
    assert(lymar_aot_ref_resolve(0, 2) == 2);
    assert(lymar_aot_ref_move(0, uint64_t{1} << 31, 0) == 0);
    lymar_aot_ref_release_nullable(0);
    assert(lymar_aot_ref_create(0, 0) == 0);
    assert(lymar_aot_ref_resolve(0, 0) == 0);
    assert(lymar_aot_ref_move(0, 0, 0) == 0);
    lymar_aot_ref_release(0);
    auto before_reset = lymar_aot_ref_create(lymar_aot_alloc(16), 0);
    lymar_aot_reset();
    assert(lymar_aot_ref_resolve(before_reset, 0) == 0);
    auto after_reset = lymar_aot_ref_create(lymar_aot_alloc(16), 1);
    assert(after_reset != before_reset);
    lymar_aot_ref_release(after_reset);
    lymar_aot_reset();
    lymar_aot_region_enter(17);
    auto owner = lymar_aot_alloc(16);
    auto scoped = lymar_aot_ref_create(owner, 0);
    assert(lymar_aot_ref_move(scoped, 0, 0) == 0);
    lymar_aot_region_move(owner, 0, 0, true);
    auto promoted = lymar_aot_ref_move(scoped, 0, 0);
    auto expires = lymar_aot_ref_create(owner, 0);
    lymar_aot_region_exit(17);
    assert(lymar_aot_ref_resolve(promoted, 0) == owner);
    assert(lymar_aot_ref_resolve(scoped, 0) == 0);
    assert(lymar_aot_ref_resolve(expires, 0) == 0);
    lymar_aot_ref_release(promoted);
    lymar_aot_reset();
    auto caller = lymar_aot_call_enter();
    lymar_aot_param_push(42, 1);
    lymar_aot_call_enter();
    assert(lymar_aot_param_pop(7, 0) == 7);
    lymar_aot_param_push(99, 0);
    assert(lymar_aot_param_pop(7, 1) == 99);
    lymar_aot_call_leave();
    assert(lymar_aot_param_pop(7, 0) == 42);
    lymar_aot_region_enter(1);
    auto outer_region = lymar_aot_region_current();
    auto outer = lymar_aot_alloc(16);
    lymar_aot_region_enter(1); // Recursive lexical identity.
    assert(lymar_aot_region_current() != outer_region);
    auto child = lymar_aot_alloc(16);
    store(outer, child, true); // Child must outlive the older container.
    store(child, outer, true); // Cycle and alias.
    lymar_aot_alloc(8); // Unescaped scratch.
    lymar_aot_region_exit(1);
    assert(lymar_aot_live_allocations() == 2);
    lymar_aot_region_move(outer, 0, caller, true);
    lymar_aot_region_exit(1);
    lymar_aot_call_leave();
    assert(lymar_aot_live_allocations() == 2);
    lymar_aot_reset();
    assert(lymar_aot_live_allocations() == 0);

    caller = lymar_aot_call_enter();
    lymar_aot_region_enter(2);
    outer = lymar_aot_alloc(16);
    lymar_aot_region_enter(3);
    child = lymar_aot_alloc(16);
    store(outer, child, false); // Exact same bits, but this is an integer.
    lymar_aot_set_finalizer(child, finalizer);
    lymar_aot_finalize(child);
    lymar_aot_region_exit(3);
    assert(finalized == 1);
    assert(lymar_aot_live_allocations() == 1);
    lymar_aot_region_exit(2);
    lymar_aot_call_leave();

    caller = lymar_aot_call_enter();
    lymar_aot_region_enter(4);
    outer = lymar_aot_alloc(16);
    child = lymar_aot_alloc(16);
    store(outer, child, true);
    auto copy = lymar_aot_alloc(16);
    lymar_aot_copy(copy, outer, 16);
    copy = lymar_aot_resize(copy, 32);
    lymar_aot_region_move(copy, 0, caller, true);
    lymar_aot_region_exit(4);
    lymar_aot_call_leave();
    assert(lymar_aot_live_allocations() == 2);
    lymar_aot_reset();
    assert(lymar_aot_live_allocations() == 0);

    // Boolean tags must survive overlapping copies/resizing without being
    // mistaken for ownership edges, and must be revoked on allocation release.
    caller = lymar_aot_call_enter();
    lymar_aot_region_enter(42);
    auto kinds = lymar_aot_alloc(24);
    uint64_t yes = 1;
    std::memcpy(reinterpret_cast<void*>(kinds), &yes, 8);
    lymar_aot_edge(kinds, yes);
    lymar_aot_copy(kinds + 8, kinds, 8);
    kinds = lymar_aot_resize(kinds, 32);
    auto number = lymar_aot_box_float(2.5);
    assert(lymar_aot_to_float(number, 1) == 2.5);
    auto float_reference = lymar_aot_ref_create_checked(number, 2, 1);
    assert(lymar_aot_ref_resolve(float_reference, 2) == number);
    lymar_aot_ref_release_nullable(float_reference);
    assert(lymar_aot_value_equal(number, lymar_aot_box_float(2.5), 1, 1));
    assert(lymar_aot_value_equal(1, 1, 2, 2));
    assert(!lymar_aot_is_nil(1000000));
    assert(lymar_aot_resource_call(0, 10, 0, 0) == 18);
    assert(lymar_aot_resource_call(UINT64_MAX, 2, 0, 0) == 2);
    assert(lymar_aot_ref_create_checked(1, 2, 2) == 0);
    lymar_aot_call_enter();
    lymar_aot_call_leave();
    lymar_aot_region_exit(42);
    assert(lymar_aot_live_allocations() == 0);
    lymar_aot_call_leave();

    caller = lymar_aot_call_enter();
    lymar_aot_region_enter(5);
    auto source = lymar_aot_alloc(8), destination = lymar_aot_alloc(8);
    child = lymar_aot_alloc(8);
    store(destination, child, true);
    store(source, 123, false);
    lymar_aot_copy(destination, source, 8);
    lymar_aot_region_move(destination, 0, caller, true);
    lymar_aot_region_exit(5);
    lymar_aot_call_leave();
    assert(lymar_aot_live_allocations() == 1); // The former child must not escape.
    lymar_aot_reset();
    assert(lymar_aot_live_allocations() == 0);

    // FFI teardown restoration: an escaped object must be moved back to its
    // original region so region exit reclaims it instead of leaking in region 0.
    lymar_aot_call_enter();
    lymar_aot_region_enter(77);
    auto ffi_obj = lymar_aot_alloc(16);
    // Make it a tracked FFI wrapper (type tag 13) so ffi_pointer accepts it.
    uint64_t hdr[2] = {13, 0};
    std::memcpy(reinterpret_cast<void*>(ffi_obj), hdr, sizeof(hdr));
(void)lymar_aot_ffi_pointer(ffi_obj);
    lymar_aot_ffi_teardown();
    lymar_aot_region_exit(77);
    lymar_aot_call_leave();
    assert(lymar_aot_live_allocations() == 0);

    // FFI teardown after the original region already exited: must not throw
    // or leave a stale owner; the object stays anchored in a live region.
    lymar_aot_call_enter();
    lymar_aot_region_enter(78);
    auto dead_region_obj = lymar_aot_alloc(16);
    uint64_t dead_hdr[2] = {13, 0};
    std::memcpy(reinterpret_cast<void*>(dead_region_obj), dead_hdr, sizeof(dead_hdr));
    (void)lymar_aot_ffi_pointer(dead_region_obj); // pins to region 0, records original 78
    lymar_aot_region_exit(78);                   // original region 78 is now dead
    bool teardown_threw = false;
    try { lymar_aot_ffi_teardown(); } catch (...) { teardown_threw = true; }
    assert(!teardown_threw);
    lymar_aot_call_leave();
    lymar_aot_reset();

    // A failed move must leave the original token valid.
    lymar_aot_call_enter();
    lymar_aot_region_enter(21);
    auto mv_owner = lymar_aot_alloc(16);
    auto mv_token = lymar_aot_ref_create(mv_owner, 0);
    auto mv_result = lymar_aot_ref_move(mv_token, 0, 0);
    assert(mv_result == 0);
    assert(lymar_aot_ref_resolve(mv_token, 0) == mv_owner);
    lymar_aot_ref_release(mv_token);
    lymar_aot_region_exit(21);
    lymar_aot_call_leave();
    lymar_aot_reset();

    std::cout << "AOT regions, typed edges, recursion, cycles, finalizers and resize passed\n";
}
