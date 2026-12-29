#include "backend/vm/register.hh"
#include "backend/vm/reference_ops.hh"
#include "backend/vm/vm_list.hh"
#include "backend/native/abi.hh"
#include "backend/native/emitter.hh"
#include "backend/fyra/fyra.hh"
#include "lir/serializer.hh"
#include "lir/functions.hh"
#include "lir/verifier.hh"
#include "memory/lir_analysis.hh"
#include <cassert>
#include <filesystem>
#include <iostream>
#include <thread>
#if defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#endif
extern "C" void lymar_aot_reset();

using namespace LM::LIR;
using Machine = LM::Backend::VM::Register::RegisterVM;
LIR_Function probe() {
    LIR_Function f("memory_probe.checked", 0);
    f.register_count = 7;
    f.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
    f.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 1, make_i64(41));
    f.instructions.emplace_back(LIR_Op::ListAppend, LM::LIR::Type::Void, UINT32_MAX, 0, 1);
    f.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 2, 0, UINT32_MAX, 0, LM::LIR::Type::Ptr);
    f.instructions.emplace_back(LIR_Op::RefMove, LM::LIR::Type::U64, 6, 2, UINT32_MAX, 0, LM::LIR::Type::U64);
    f.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 3, 6, UINT32_MAX, 0, LM::LIR::Type::U64);
    f.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 4, make_i64(0));
    f.instructions.emplace_back(LIR_Op::ListIndex, LM::LIR::Type::I64, 5, 3, 4);
    f.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 6, UINT32_MAX, 0, LM::LIR::Type::U64);
    LIR_Inst store(LIR_Op::StoreGlobal, LM::LIR::Type::Void, UINT32_MAX, 5, UINT32_MAX);
    store.func_name = "reference_result";
    f.instructions.push_back(store);
    f.instructions.emplace_back(LIR_Op::CallBuiltin, std::string("print"), std::vector<Reg>{5}, std::vector<LM::LIR::Type>{LM::LIR::Type::I64});
    f.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 5, UINT32_MAX);
    return f;
}
int main(int argc, char** argv) {
    assert(argc == 2);
    FunctionUtils::initializeFunctions();
    std::filesystem::path directory(argv[1]);
    std::filesystem::create_directories(directory);
    auto f = Serializer::deserialize(Serializer::serialize(probe()));
    std::vector<std::string> errors;
    assert(Verifier::verify(f, errors));
    Machine vm;
    vm.execute(f);
    assert(as_i64(vm.get_global("reference_result")) == 41);
    vm.reset();

    // Regression Test: Non-pointer ListIndex stale-destination reset
    {
        LIR_Function f_stale("stale_dest_probe", 0);
        f_stale.register_count = 3;
        // r0 = 123 (non-pointer / non-list)
        f_stale.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 0, make_i64(123));
        // r1 = 0 (index)
        f_stale.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 1, make_i64(0));
        // Seed r2 = 999 (non-nil destination)
        f_stale.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 2, make_i64(999));
        // ListIndex r2 = r0[r1]
        f_stale.instructions.emplace_back(LIR_Op::ListIndex, LM::LIR::Type::Ptr, 2, 0, 1);
        LIR_Inst store(LIR_Op::StoreGlobal, LM::LIR::Type::Void, UINT32_MAX, 2, UINT32_MAX);
        store.func_name = "stale_result";
        f_stale.instructions.push_back(store);
        f_stale.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 2, UINT32_MAX);

        Machine vm_stale;
        vm_stale.execute(f_stale);
        // Destination r2 MUST be reset to VAL_NIL when receiver is not a list or tuple
        assert(IS_NIL(vm_stale.get_global("stale_result")));
    }
    using ReferenceOps = LM::Backend::VM::Register::ReferenceOperations;
    auto nil_token = ReferenceOps::create(vm, VAL_NIL, LM::Memory::ReferenceNullable);
    assert(nil_token == 0);
    assert(IS_NIL(ReferenceOps::resolve(vm, nil_token, LM::Memory::ReferenceNullable)));
    assert(ReferenceOps::move(vm, nil_token, LM::Memory::ReferenceMoveNullable) == 0);
    ReferenceOps::release(vm, nil_token, LM::Memory::ReferenceNullable);
    for (int operation=0; operation<5; ++operation) {
        bool failed = false;
        try {
            if (operation==0) (void)ReferenceOps::create(vm, VAL_NIL, 0);
            if (operation==1) (void)ReferenceOps::resolve(vm, nil_token, 0);
            if (operation==2) (void)ReferenceOps::move(vm, nil_token, 0);
            if (operation==3) ReferenceOps::release(vm, nil_token, 0);
            if (operation==4) (void)ReferenceOps::create(vm, make_i64(0), LM::Memory::ReferenceNullable);
        } catch (const std::exception&) { failed = true; }
        assert(failed);
    }
    // Hosted native field access shares VM validation, including nil, erased
    // wrong types, bounds, and use after reset. No ABI table extension is needed.
    auto& api = LM::Backend::Native::host_api();
    using NativeHelper = LM::Backend::Native::Helper;
    auto native_frame = api.helper(&vm, static_cast<uint32_t>(NativeHelper::FrameNew), make_i64(1), VAL_NIL, VAL_NIL, "Checked", nullptr, 0);
    api.helper(&vm, static_cast<uint32_t>(NativeHelper::FrameSet), native_frame, make_i64(0), make_i64(7), "", nullptr, 0);
    assert(as_i64(api.helper(&vm, static_cast<uint32_t>(NativeHelper::FrameGet), native_frame, make_i64(0), VAL_NIL, "", nullptr, 0)) == 7);
    auto wrong_type = BOX_PTR(lm_list_new()); vm.register_native_allocation(wrong_type);
    for (auto receiver : {VAL_NIL, wrong_type}) for (auto operation : {NativeHelper::FrameGet, NativeHelper::FrameSet}) {
        bool failed = false;
        try { api.helper(&vm, static_cast<uint32_t>(operation), receiver, make_i64(0), make_i64(1), "", nullptr, 0); }
        catch (const std::exception&) { failed = true; }
        assert(failed);
    }
    for (auto index : {-1, 1}) {
        bool failed = false;
        try { api.helper(&vm, static_cast<uint32_t>(NativeHelper::FrameGet), native_frame, make_i64(index), VAL_NIL, "", nullptr, 0); }
        catch (const std::exception&) { failed = true; }
        assert(failed);
    }
    vm.reset();
    bool expired_frame = false;
    try { api.helper(&vm, static_cast<uint32_t>(NativeHelper::FrameGet), native_frame, make_i64(0), VAL_NIL, "", nullptr, 0); }
    catch (const std::exception&) { expired_frame = true; }
    assert(expired_frame);
    // A token into a region becomes invalid before it can dereference freed data.
    vm.native_region(LIR_Op::RegionEnter, 1);
    auto object = BOX_PTR(lm_list_new());
    vm.register_native_allocation(object);
    auto token = vm.borrow_memory(object, false);
    vm.native_region(LIR_Op::RegionExit, 1);
    bool rejected = false;
    try { vm.resolve_memory(token, false); } catch (const std::exception&) { rejected = true; }
    assert(rejected);
    rejected = false;
    try { vm.release_memory_borrow(token); } catch (const std::exception&) { rejected = true; }
    assert(rejected);
#if defined(__linux__) && defined(__x86_64__)
    std::string error;
    auto shared = (directory / "checked.so").string();
    assert(LM::Backend::Native::emit_shared_module(f, "memory_probe", shared, 2, error));
    auto* handle = dlopen(shared.c_str(), RTLD_NOW);
    if (!handle) throw std::runtime_error(dlerror());
    auto version = reinterpret_cast<uint32_t(*)()>(dlsym(handle, "lymar_module_abi_version"));
    assert(version && version() == LM::Backend::Native::ABI_VERSION);
    auto entry = reinterpret_cast<LM::Backend::Native::Entry>(dlsym(handle, "memory_probe.checked"));
    assert(entry);
    assert(as_i64(entry(&LM::Backend::Native::host_api(), &vm, nullptr, 0)) == 41);
    auto old_api = LM::Backend::Native::host_api(); old_api.version = 2;
    rejected = false;
    try { entry(&old_api, &vm, nullptr, 0); } catch (const std::exception&) { rejected = true; }
    assert(rejected);
    vm.reset();
    dlclose(handle);
    f.name = "main";
    // Globals are separately covered; keep executable probe focused on refs.
    f.instructions.erase(f.instructions.end() - 3);
    for (int level = 0; level < 3; ++level) {
        LM::Backend::Fyra::FyraCompiler compiler;
        auto output = (directory / ("checked-o" + std::to_string(level))).string();
        auto result = compiler.compile_aot(f, output, LM::Backend::Fyra::Platform::Linux,
            LM::Backend::Fyra::Architecture::X86_64, static_cast<LM::Backend::Fyra::OptimizationLevel>(level));
        if (!result.success) throw std::runtime_error(result.error_message);
    }
#endif
    LIR_Function closed("closed", 0);
    closed.register_count = 3;
    closed.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
    closed.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
    closed.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
    closed.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
    auto escaped = closed;
    escaped.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::U64, UINT32_MAX, 1, UINT32_MAX);
    assert(!LM::Memory::eliminate_proven_local_borrows(escaped));
    assert(LM::Memory::eliminate_proven_local_borrows(closed));
    assert(closed.instructions[2].op == LIR_Op::Mov);

    // Reverse borrow checker: multi-instruction NewFrame borrow across intervening ops
    {
        LIR_Function frame_borrow("frame_borrow", 0);
        frame_borrow.register_count = 6;
        frame_borrow.instructions.emplace_back(LIR_Op::NewFrame, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX, 1);
        frame_borrow.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 1, make_i64(42));
        frame_borrow.instructions.emplace_back(LIR_Op::FrameSetField, LM::LIR::Type::Void, 0, 0, 1);
        frame_borrow.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 2, 0, UINT32_MAX);
        frame_borrow.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 3, make_i64(7));
        frame_borrow.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 4, 2, UINT32_MAX);
        frame_borrow.instructions.emplace_back(LIR_Op::FrameGetField, LM::LIR::Type::I64, 5, 4, 0);
        frame_borrow.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 2, UINT32_MAX);
        frame_borrow.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 5, UINT32_MAX);
        assert(LM::Memory::eliminate_proven_local_borrows(frame_borrow));
        assert(frame_borrow.instructions[3].op == LIR_Op::Nop);
        assert(frame_borrow.instructions[5].op == LIR_Op::Mov);
        assert(frame_borrow.instructions[5].a == 0);
        assert(frame_borrow.instructions[7].op == LIR_Op::Nop);
    }

    // Reverse borrow checker: invalidated by OwnershipConsume while borrow is live
    {
        LIR_Function consumed("consumed_while_borrowed", 0);
        consumed.register_count = 3;
        consumed.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        consumed.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        consumed.instructions.emplace_back(LIR_Op::OwnershipConsume, LM::LIR::Type::Void, UINT32_MAX, 0, UINT32_MAX);
        consumed.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        consumed.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(consumed));
    }

    // Reverse borrow checker: Mov alias to owner, then a call passes the alias.
    // The call may mutate through the alias, so the borrow must not be elided.
    {
        LIR_Function alias_escape("alias_escape", 0);
        alias_escape.register_count = 6;
        alias_escape.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        alias_escape.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        alias_escape.instructions.emplace_back(LIR_Op::Mov, LM::LIR::Type::Ptr, 3, 0, UINT32_MAX);
        alias_escape.instructions.emplace_back(LIR_Op::CallVoid, std::string("unknown_mutator"), std::vector<LM::LIR::Reg>{3});
        alias_escape.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        alias_escape.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        alias_escape.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 2, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(alias_escape));
        assert(alias_escape.instructions[1].op == LIR_Op::RefCreate);
    }

    // Reverse borrow checker: a call through an alias after RefResolve but
    // before RefRelease must invalidate. The borrow is live for the whole span
    // from RefCreate to RefRelease, not only up to RefResolve.
    {
        LIR_Function alias_post_resolve("alias_post_resolve", 0);
        alias_post_resolve.register_count = 6;
        alias_post_resolve.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        alias_post_resolve.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        alias_post_resolve.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        alias_post_resolve.instructions.emplace_back(LIR_Op::Mov, LM::LIR::Type::Ptr, 3, 0, UINT32_MAX);
        alias_post_resolve.instructions.emplace_back(LIR_Op::CallVoid, std::string("unknown_mutator"), std::vector<LM::LIR::Reg>{3});
        alias_post_resolve.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        alias_post_resolve.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 2, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(alias_post_resolve));
        assert(alias_post_resolve.instructions[1].op == LIR_Op::RefCreate);
    }

    // Reverse borrow checker: direct owner field write after RefResolve and
    // before RefRelease must invalidate the borrow.
    {
        LIR_Function owner_write_post_resolve("owner_write_post_resolve", 0);
        owner_write_post_resolve.register_count = 6;
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::NewFrame, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX, 2);
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::I64, 4, make_i64(9));
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::FrameSetField, LM::LIR::Type::Void, 0, 0, 4);
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        owner_write_post_resolve.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 4, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(owner_write_post_resolve));
        assert(owner_write_post_resolve.instructions[2].op == LIR_Op::RefCreate);
    }

    // Reverse borrow checker: direct owner consume after RefResolve and
    // before RefRelease must invalidate the borrow.
    {
        LIR_Function owner_consume_post_resolve("owner_consume_post_resolve", 0);
        owner_consume_post_resolve.register_count = 4;
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::OwnershipConsume, LM::LIR::Type::Void, UINT32_MAX, 0, UINT32_MAX);
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        owner_consume_post_resolve.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 2, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(owner_consume_post_resolve));
        assert(owner_consume_post_resolve.instructions[1].op == LIR_Op::RefCreate);
    }

    // Reverse borrow checker: direct call passing the owner after RefResolve
    // and before RefRelease must invalidate the borrow.
    {
        LIR_Function owner_call_post_resolve("owner_call_post_resolve", 0);
        owner_call_post_resolve.register_count = 4;
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 2, 1, UINT32_MAX);
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::CallVoid, std::string("unknown_mutator"), std::vector<LM::LIR::Reg>{0});
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        owner_call_post_resolve.instructions.emplace_back(LIR_Op::Return, LM::LIR::Type::I64, UINT32_MAX, 2, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(owner_call_post_resolve));
        assert(owner_call_post_resolve.instructions[1].op == LIR_Op::RefCreate);
    }

    // Reverse borrow checker: conflicting writable borrow while another is live
    {
        LIR_Function conflict("conflicting_borrow", 0);
        conflict.register_count = 5;
        conflict.instructions.emplace_back(LIR_Op::ListCreate, LM::LIR::Type::Ptr, 0, UINT32_MAX, UINT32_MAX);
        conflict.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
        conflict.instructions.emplace_back(LIR_Op::RefCreate, LM::LIR::Type::U64, 2, 0, UINT32_MAX, LM::Memory::ReferenceWritable);
        conflict.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 3, 1, UINT32_MAX);
        conflict.instructions.emplace_back(LIR_Op::RefResolve, LM::LIR::Type::Ptr, 4, 2, UINT32_MAX, LM::Memory::ReferenceWritable);
        conflict.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 2, UINT32_MAX);
        conflict.instructions.emplace_back(LIR_Op::RefRelease, LM::LIR::Type::Void, UINT32_MAX, 1, UINT32_MAX);
        assert(!LM::Memory::eliminate_proven_local_borrows(conflict));
    }

    std::cout << "Reference VM/native/AOT lowering, ABI rejection and local proof passed\n";
}
