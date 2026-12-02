#include "abi.hh"
#include "direct_operations.hh"
#include "backend/vm/reference_ops.hh"
#include "backend/vm/constant_utils.hh"
#include "backend/vm/register.hh"
#include "backend/vm/resource_manager.hh"
#include "backend/vm/vm_dict.hh"
#include "backend/vm/vm_list.hh"
#include "backend/vm/vm_tuple.hh"
#include "lir/builtin_functions.hh"
#include "lir/function_registry.hh"
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <limits>
#include <vector>

namespace LM::Backend::Native {
using Machine = VM::Register::RegisterVM;
namespace {
template <class T> T *object(LmValue v, uint32_t type) {
  auto *h = IS_PTR(v) ? static_cast<ObjHeader *>(UNBOX_PTR(v)) : nullptr;
  return h && h->type_id == type ? reinterpret_cast<T *>(h) : nullptr;
}
bool truthy(LmValue v) {
  if (v == VAL_NIL || v == VAL_FALSE || v == 0)
    return false;
  if (IS_INT(v))
    return UNBOX_INT(v) != 0;
  if (is_numeric(v))
    return as_float(v) != 0.0;
  return true;
}
const char *string_data(LmValue value) {
  if (auto *str = object<LmStringHeader>(value, TYPE_STRING))
    return str->data;
  if (auto *box = object<LmBox>(value, TYPE_BOX);
      box && box->type == LM_BOX_STRING)
    return static_cast<const char *>(box->value.as_ptr);
  throw std::runtime_error("Native callable name is not a string");
}
LmValue direct_frame_get(void* context, LmValue value, uint32_t index, bool atomic) {
  auto* frame = static_cast<Machine*>(context)->checked_frame(value, index);
  return atomic ? lm_frame_get_field_atomic(frame, index) : frame->fields[index];
}
LmValue direct_frame_set(void* context, LmValue value, uint32_t index, LmValue child, bool atomic) {
  auto& vm = *static_cast<Machine*>(context);
  auto* frame = vm.checked_frame(value, index);
  if (atomic) vm.transfer_native_ownership(child, value);
  if (atomic) lm_frame_set_field_atomic(frame, index, child);
  else frame->fields[index] = child;
  if (!atomic) vm.transfer_native_ownership(child, value);
  return VAL_NIL;
}
LmValue direct_sequence_get(LmValue value, int64_t index) {
  if (auto* list = object<LmList>(value, TYPE_LIST)) return lm_list_get(list, index);
  if (auto* tuple = object<LmTuple>(value, TYPE_TUPLE)) return lm_tuple_get(tuple, index);
  return VAL_NIL;
}
LmValue direct_sequence_set(void* context, LmValue value, LmValue key, LmValue child) {
  auto& vm = *static_cast<Machine*>(context);
  if (auto* list = object<LmList>(value, TYPE_LIST)) lm_list_set(list, as_i64(key), child);
  else if (auto* tuple = object<LmTuple>(value, TYPE_TUPLE)) lm_tuple_set(tuple, as_i64(key), child);
  else if (auto* dict = object<LmDict>(value, TYPE_DICT)) {
    lm_dict_set(dict, key, child);
    vm.transfer_native_ownership(key, value);
  } else return VAL_NIL;
  vm.transfer_native_ownership(child, value);
  return VAL_NIL;
}
LmValue direct_list_append(void* context, LmValue value, LmValue child) {
  if (auto* list = object<LmList>(value, TYPE_LIST)) {
    lm_list_append(list, child);
    static_cast<Machine*>(context)->transfer_native_ownership(child, value);
  }
  return VAL_NIL;
}
LmValue direct_list_length(LmValue value) {
  auto* list = object<LmList>(value, TYPE_LIST);
  return make_i64(list ? list->size : 0);
}
LmValue direct_dict_get(LmValue value, LmValue key) {
  auto* dict = object<LmDict>(value, TYPE_DICT);
  return dict ? lm_dict_get(dict, key) : VAL_NIL;
}
LmValue direct_dict_has(LmValue value, LmValue key) {
  auto* dict = object<LmDict>(value, TYPE_DICT);
  return dict && lm_dict_contains(dict, key) ? VAL_TRUE : VAL_FALSE;
}
LmValue direct_dict_length(LmValue value) {
  auto* dict = object<LmDict>(value, TYPE_DICT);
  return make_i64(dict ? dict->size : 0);
}
LmValue direct_string_index(LmValue value, int64_t index) {
  auto* str = object<LmStringHeader>(value, TYPE_STRING);
  if (!str || index < 0 || static_cast<uint64_t>(index) >= str->len) return VAL_NIL;
  return make_i64(static_cast<unsigned char>(str->data[index]));
}
LmValue direct_string_contains(LmValue a, LmValue b) {
  return lm_str_contains(object<LmStringHeader>(a, TYPE_STRING), object<LmStringHeader>(b, TYPE_STRING)) ? VAL_TRUE : VAL_FALSE;
}
LmValue direct_string_starts_with(LmValue a, LmValue b) {
  return lm_str_starts_with(object<LmStringHeader>(a, TYPE_STRING), object<LmStringHeader>(b, TYPE_STRING)) ? VAL_TRUE : VAL_FALSE;
}
LmValue direct_string_ends_with(LmValue a, LmValue b) {
  return lm_str_ends_with(object<LmStringHeader>(a, TYPE_STRING), object<LmStringHeader>(b, TYPE_STRING)) ? VAL_TRUE : VAL_FALSE;
}
LmValue direct_string_index_of(LmValue a, LmValue b) {
  return make_i64(lm_str_index_of(object<LmStringHeader>(a, TYPE_STRING), object<LmStringHeader>(b, TYPE_STRING)));
}
LmValue direct_string_byte_length(LmValue value) {
  auto* str = object<LmStringHeader>(value, TYPE_STRING);
  return make_i64(str ? str->len : 0);
}
// Mirrors RegisterVM::value_to_ptr (ops/memory.cpp): foreign-ptr boxes
// unwrap, other pointers pass through, integers are raw addresses.
void* ffi_value_to_ptr(LmValue v) {
  if (IS_PTR(v)) {
    auto* h = static_cast<ObjHeader *>(UNBOX_PTR(v));
    if (h->type_id == TYPE_FOREIGN_PTR)
      return reinterpret_cast<ObjForeignPtr *>(h)->ptr;
    return UNBOX_PTR(v);
  }
  if (is_integer(v))
    return reinterpret_cast<void *>(static_cast<uintptr_t>(as_i64(v)));
  return nullptr;
}
LmValue direct_string_byte_at(LmValue value, int64_t index) {
  return make_i64(lm_str_byte_at(object<LmStringHeader>(value, TYPE_STRING), index));
}
const DirectOperations direct_ops{1, sizeof(DirectOperations),
#define LM_NATIVE_OP(result, name, parameters) direct_##name,
#include "direct_operations_fields.hh"
#undef LM_NATIVE_OP
};
LmValue helper(void *context, uint32_t operation, LmValue a, LmValue b,
               LmValue c, const char *text, const LmValue *args, size_t count) {
  auto &vm = *static_cast<Machine *>(context);
  auto own = [&](LmValue value) {
    vm.register_native_allocation(value);
    return value;
  };
  auto transfer = [&](LmValue child, LmValue container) {
    vm.transfer_native_ownership(child, container);
  };
  auto field = [&](LmValue frame, int i) {
    return object<LmFrame>(frame, TYPE_FRAME)
               ? lm_frame_get_field(UNBOX_PTR(frame), i)
               : VAL_NIL;
  };
  auto frame = [&](const char *name, int fields) {
    return own(BOX_PTR(lm_frame_alloc(name, fields)));
  };
  auto unwrap = [&](LmValue value) {
    return object<LmFrame>(value, TYPE_FRAME) ? field(value, 1) : value;
  };
  auto sequence = [&](LmValue value) {
    std::vector<LmValue> result;
    if (auto *list = object<LmList>(value, TYPE_LIST))
      result.assign(list->data, list->data + list->size);
    else if (value != VAL_NIL)
      result.push_back(value);
    return result;
  };
  switch (static_cast<Helper>(operation)) {
  case Helper::DirectOperations:
    if (a != 1) throw std::runtime_error("Unsupported native direct operations version");
    return reinterpret_cast<uintptr_t>(&direct_ops);
  case Helper::RefCreate: return make_u64(Backend::VM::Register::ReferenceOperations::create(vm, a, as_u64(b)));
  case Helper::RefResolve: return Backend::VM::Register::ReferenceOperations::resolve(vm, as_u64(a), as_u64(b));
  case Helper::RefMove: return make_u64(Backend::VM::Register::ReferenceOperations::move(vm, as_u64(a), as_u64(b)));
  case Helper::RefRelease: Backend::VM::Register::ReferenceOperations::release(vm, as_u64(a), as_u64(b)); return VAL_NIL;
  case Helper::OwnershipConsume: vm.consume_memory(a); return VAL_NIL;
  case Helper::Add:
    return own(lm_add(a, b));
  case Helper::Sub:
    return own(lm_sub(a, b));
  case Helper::Mul:
    return own(lm_mul(a, b));
  case Helper::Div:
    return own(lm_div(a, b));
  case Helper::Neg:
    return lm_sub(make_i64(0), a);
  case Helper::Mod:
    if (is_integer(a) && is_integer(b))
      return as_i128(b) ? make_i128(as_i128(a) % as_i128(b)) : VAL_NIL;
    return as_float(b) ? make_float(std::fmod(as_float(a), as_float(b)))
                       : VAL_NIL;
  case Helper::StringNew:
    return own(BOX_PTR(lm_str_from_bytes(text, as_i64(a))));
  case Helper::Cast: {
    auto type = static_cast<LIR::Type>(as_i64(b));
    auto *str = object<LmStringHeader>(a, TYPE_STRING);
    if (type == LIR::Type::F64 || type == LIR::Type::F32) {
      if (str) {
        try {
          return own(make_float(std::stod(std::string(str->data, str->len))));
        } catch (...) {
        }
      }
      return own(make_float(as_float(a)));
    }
    if (type == LIR::Type::I64) {
      if (str) {
        try {
          return make_i64(std::stoll(std::string(str->data, str->len)));
        } catch (...) {
          if (str->len)
            return make_i64(static_cast<unsigned char>(str->data[0]));
        }
      }
      return make_i64(as_i64(a));
    }
    if (type == LIR::Type::Bool)
      return truthy(a) ? VAL_TRUE : VAL_FALSE;
    return a;
  }
  case Helper::ToString:
    return own(BOX_PTR(lm_value_to_string(a)));
  case Helper::StringIndex: return direct_string_index(a, as_i64(b));
  case Helper::Concat:
  case Helper::Format: {
    auto *x = object<LmStringHeader>(a, TYPE_STRING);
    auto *y = object<LmStringHeader>(b, TYPE_STRING);
    bool free_x = !x, free_y = !y;
    if (!x) {
      if (static_cast<Helper>(operation) == Helper::Concat && y &&
          is_integer(a) && as_i64(a) >= 0 && as_i64(a) <= 255) {
        char byte = static_cast<char>(as_i64(a));
        x = lm_str_from_bytes(&byte, 1);
      } else
        x = lm_value_to_string(a);
    }
    if (!y)
      y = lm_value_to_string(b);
    auto result = own(BOX_PTR(static_cast<Helper>(operation) == Helper::Concat
                                  ? lm_str_concat(x, y)
                                  : lm_str_format(x, y)));
    if (free_x)
      lm_str_free(x);
    if (free_y)
      lm_str_free(y);
    return result;
  }
  case Helper::FrameNew:
    return frame(text, as_i64(a));
  case Helper::FrameGet: {
    auto index = as_i64(b);
    if (index < 0 || static_cast<uint64_t>(index) > UINT32_MAX) throw std::runtime_error("Invalid frame field index");
    return direct_frame_get(context, a, static_cast<uint32_t>(index), false);
  }
  case Helper::FrameSet: {
    auto index = as_i64(b);
    if (index < 0 || static_cast<uint64_t>(index) > UINT32_MAX) throw std::runtime_error("Invalid frame field index");
    return direct_frame_set(context, a, static_cast<uint32_t>(index), c, false);
  }
  case Helper::ListNew:
    return own(BOX_PTR(lm_list_new()));
  case Helper::ListAppend: return direct_list_append(context, a, b);
  case Helper::ListGet:
  case Helper::TupleGet: return direct_sequence_get(a, as_i64(b));
  case Helper::ListSet:
  case Helper::TupleSet:
  case Helper::DictSet: return direct_sequence_set(context, a, b, c);
  case Helper::ListLen: return direct_list_length(a);
  case Helper::TupleNew:
    return own(BOX_PTR(lm_tuple_new(as_i64(a))));
  case Helper::TupleLen:
    if (auto *tuple = object<LmTuple>(a, TYPE_TUPLE))
      return make_i64(tuple->size);
    return make_i64(0);
  case Helper::DictNew:
    return own(BOX_PTR(lm_dict_new(hash_boxed_value, cmp_boxed_value)));
  case Helper::DictGet: return direct_dict_get(a, b);
  case Helper::DictHas: return direct_dict_has(a, b);
  case Helper::DictLen: return direct_dict_length(a);
  case Helper::DictItems: {
    auto result = own(BOX_PTR(lm_list_new()));
    if (auto *dict = object<LmDict>(a, TYPE_DICT)) {
      uint64_t size = 0;
      auto *items = lm_dict_items(dict, &size);
      for (uint64_t i = 0; i < size; ++i) {
        auto pair = own(BOX_PTR(lm_tuple_new(2)));
        lm_tuple_set(static_cast<LmTuple *>(UNBOX_PTR(pair)), 0, items[2 * i]);
        lm_tuple_set(static_cast<LmTuple *>(UNBOX_PTR(pair)), 1,
                     items[2 * i + 1]);
        transfer(items[2 * i], pair);
        transfer(items[2 * i + 1], pair);
        lm_list_append(static_cast<LmList *>(UNBOX_PTR(result)), pair);
        transfer(pair, result);
      }
      free(items);
    }
    return result;
  }
  case Helper::Ok:
  case Helper::Error:
  case Helper::Enum: {
    bool enumeration = static_cast<Helper>(operation) == Helper::Enum;
    auto result =
        frame(enumeration ? "__lir_internal_enum__"
                          : (static_cast<Helper>(operation) == Helper::Ok
                                 ? "__lir_internal_ok__"
                                 : "__lir_internal_error__"),
              enumeration ? 3 : 2);
    lm_frame_set_field(UNBOX_PTR(result), 0,
                       enumeration ? b
                                   : make_i64(static_cast<Helper>(operation) ==
                                              Helper::Error));
    lm_frame_set_field(UNBOX_PTR(result), 1, a);
    transfer(a, result);
    if (enumeration) {
      auto name = own(BOX_PTR(lm_str_from_cstr(text)));
      lm_frame_set_field(UNBOX_PTR(result), 2, name);
      transfer(name, result);
    }
    return result;
  }
  case Helper::IsError:
    return object<LmFrame>(a, TYPE_FRAME) && as_i64(field(a, 0)) != 0
               ? VAL_TRUE
               : VAL_FALSE;
  case Helper::Unwrap:
    return unwrap(a);
  case Helper::UnwrapOr:
    return object<LmFrame>(a, TYPE_FRAME) && as_i64(field(a, 0)) != 0
               ? b
               : unwrap(a);
  case Helper::Tag:
    return field(a, 0);
  case Helper::Payload:
    return field(a, 1);
  case Helper::GlobalGet:
    return vm.get_global(text);
  case Helper::GlobalSet:
    vm.set_global(text, a);
    return VAL_NIL;
  case Helper::Transfer:
    transfer(a, b);
    return VAL_NIL;
  case Helper::CallableName:
    if (auto *tuple = object<LmTuple>(a, TYPE_TUPLE))
      return lm_tuple_get(tuple, 0);
    return a;
  case Helper::ClosureBound:
    return object<LmTuple>(a, TYPE_TUPLE) ? VAL_TRUE : VAL_FALSE;
  case Helper::Callback: {
    std::vector<LmValue> arguments(args, args + count);
    if (LIR::BuiltinUtils::isBuiltinFunction(text)) {
      auto builtin = LIR::LIRBuiltinFunctions::getInstance().getFunction(text);
      if (!builtin->acceptsArgumentCount(count))
        throw std::runtime_error("Builtin argument count mismatch: " + std::string(text));
      return helper(context, static_cast<uint32_t>(Helper::Builtin), a, b, c,
                    text, args, count);
    }
    return vm.invoke_for_callback(text, arguments, true);
  }
  case Helper::ResourceCreate: {
    auto arguments = sequence(b);
    auto id = VM::ResourceManager::getInstance().create(
        static_cast<VM::ResourceType>(as_i64(a)), arguments);
    vm.track_resource(id);
    return id == -1 ? VAL_NIL : make_i64(id);
  }
  case Helper::ResourceDestroy:
    VM::ResourceManager::getInstance().destroy(as_i64(a));
    vm.untrack_resource(as_i64(a));
    return VAL_NIL;
  case Helper::ResourceCall: {
    std::vector<LmValue> arguments;
    for (size_t i = 0; i < count; ++i) {
      auto values = sequence(args[i]);
      arguments.insert(arguments.end(), values.begin(), values.end());
    }
    if (static_cast<VM::ResourceOperation>(as_i64(b)) == VM::ResourceOperation::SEND ||
        static_cast<VM::ResourceOperation>(as_i64(b)) == VM::ResourceOperation::PUSH)
      for (auto value : arguments) vm.publish_value(value);
    auto result = VM::ResourceManager::getInstance().call(
        as_i64(a), static_cast<VM::ResourceOperation>(as_i64(b)), arguments,
        vm.get_current_fiber());
    // Resources can return graphs (e.g. read buffers); register their elements.
    if (auto *list = object<LmList>(result, TYPE_LIST))
      for (uint64_t i = 0; i < list->size; ++i)
        own(list->data[i]);
    return own(result);
  }
  case Helper::Builtin: {
    const std::string_view name = text ? text : "";
    auto arg = [&](size_t i) {
      if (i >= count)
        throw std::runtime_error("Missing native builtin argument: " + std::string(name));
      return args[i];
    };
    auto string = [&](size_t i) {
      return object<LmStringHeader>(arg(i), TYPE_STRING);
    };
    if (name == "_builtin_track") return own(arg(0));
    if (name == "_builtin_frame_atomic_add" || name == "_builtin_frame_atomic_sub") {
      vm.update_atomic_frame(arg(0), static_cast<uint32_t>(as_i64(arg(1))), arg(2),
                             name == "_builtin_frame_atomic_sub");
      return VAL_NIL;
    }
    if (name == "_builtin_frame_deinit") { vm.finalize_frame(arg(0)); return VAL_NIL; }
    if (name == "_builtin_region_call_enter") return make_i64(vm.begin_native_call());
    if (name == "_builtin_region_call_leave") {
      vm.end_native_call(as_i64(arg(0)), arg(1)); return VAL_NIL;
    }
    if (name == "_builtin_region_enter" || name == "_builtin_region_exit") {
      vm.native_region(name == "_builtin_region_enter" ? LIR::LIR_Op::RegionEnter : LIR::LIR_Op::RegionExit,
                       static_cast<uint32_t>(as_i64(arg(0)))); return VAL_NIL;
    }
    if (name == "_builtin_region_move") {
      vm.native_region(LIR::LIR_Op::RegionMove, static_cast<uint32_t>(as_i64(arg(1))), arg(0)); return VAL_NIL;
    }
    // Avoid converting entire object graphs to frontend values just to
    // inspect a collection's length inside native loops.
    if (name == "len") {
      auto value = arg(0);
      if (auto *list = object<LmList>(value, TYPE_LIST))
        return make_i64(list->size);
      if (auto *dict = object<LmDict>(value, TYPE_DICT))
        return make_i64(dict->size);
      // Match the VM and the canonical builtin: length is UTF-8 bytes,
      // including embedded NULs, not decoded codepoints or strlen().
      if (auto *str = object<LmStringHeader>(value, TYPE_STRING))
        return make_i64(str->len);
    }
    if (name == "_builtin_string_hash_bytes") {
      auto* value = string(0);
      if (!value) throw std::runtime_error("Byte hash expects a string");
      uint64_t hash = 5381;
      for (uint64_t i = 0; i < value->len; ++i)
        hash = (hash * 33 + static_cast<unsigned char>(value->data[i])) % 2147483647;
      return make_i64(hash);
    }
    if (name == "_builtin_list_slice") {
      auto *list = object<LmList>(arg(0), TYPE_LIST);
      if (!list && arg(0) != VAL_NIL) throw std::runtime_error("List slice expects a list");
      auto *result = lm_list_new();
      auto value = own(BOX_PTR(result));
      uint64_t size = list ? list->size : 0;
      auto start = std::min(size, static_cast<uint64_t>(std::max(int64_t(0), as_i64(arg(1)))));
      auto end = std::min(size, static_cast<uint64_t>(std::max(int64_t(0), as_i64(arg(2)))));
      for (auto i = start; i < end; ++i) {
        lm_list_append(result, list->data[i]);
        transfer(list->data[i], value);
      }
      return value;
    }
    if (name == "_builtin_list_reserve") {
      auto *list = object<LmList>(arg(0), TYPE_LIST);
      if (list) {
        int64_t cap = as_i64(arg(1));
        if (cap > 0) lm_list_reserve(list, static_cast<uint64_t>(cap));
      }
      return VAL_NIL;
    }
    if (name == "_builtin_list_pop") {
      auto *list = object<LmList>(arg(0), TYPE_LIST);
      if (list && list->size > 0) {
        LmValue popped = list->data[list->size - 1];
        list->size -= 1;
        return popped;
      }
      return VAL_NIL;
    }
    if (name == "_builtin_list_with_capacity") {
      int64_t cap = as_i64(arg(0));
      if (cap < 0) cap = 0;
      auto *result = lm_list_new_with_capacity(static_cast<uint64_t>(cap));
      return own(BOX_PTR(result));
    }
    if (name == "_builtin_string_join") {
      auto view = [&](LmValue value) -> std::string_view {
        if (value == VAL_NIL) return {};
        if (auto *str = object<LmStringHeader>(value, TYPE_STRING)) return {str->data, str->len};
        if (auto *box = object<LmBox>(value, TYPE_BOX); box && box->type == LM_BOX_STRING) {
          auto *text = static_cast<const char*>(box->value.as_ptr);
          return text ? std::string_view(text) : std::string_view();
        }
        throw std::runtime_error("String join expects string elements");
      };
      auto *list = object<LmList>(arg(0), TYPE_LIST);
      if (!list && arg(0) != VAL_NIL) throw std::runtime_error("String join expects a list");
      auto delimiter = view(arg(1));
      uint64_t length = 0;
      auto add_length = [&](uint64_t extra) {
        if (extra > std::numeric_limits<size_t>::max() - sizeof(LmStringHeader) - 1 - length)
          throw std::length_error("Joined string is too large");
        length += extra;
      };
      for (uint64_t i = 0; list && i < list->size; ++i) {
        if (i) add_length(delimiter.size());
        add_length(view(list->data[i]).size());
      }
      auto *result = lm_str_alloc(length);
      if (!result) throw std::bad_alloc();
      uint64_t offset = 0;
      auto copy = [&](std::string_view part) {
        if (!part.empty()) std::memcpy(result->data + offset, part.data(), part.size());
        offset += part.size();
      };
      for (uint64_t i = 0; list && i < list->size; ++i) {
        if (i) copy(delimiter);
        copy(view(list->data[i]));
      }
      result->len = length;
      result->data[length] = 0;
      return own(BOX_PTR(result));
    }
    if (name == "_builtin_string_byte_len")
      return direct_string_byte_length(arg(0));
    if (name == "_builtin_string_decode_next")
      return make_i64(lm_str_decode_next(string(0), as_i64(arg(1))));
    if (name == "_builtin_string_byte_at")
      return direct_string_byte_at(arg(0), as_i64(arg(1)));
    if (name == "_builtin_substring")
      return own(
          BOX_PTR(lm_str_substring(string(0), as_i64(arg(1)), as_i64(arg(2)))));
    if (name == "_builtin_string_index_of")
      return direct_string_index_of(arg(0), arg(1));
    if (name == "_builtin_string_contains")
      return direct_string_contains(arg(0), arg(1));
    if (name == "_builtin_string_starts_with")
      return direct_string_starts_with(arg(0), arg(1));
    if (name == "_builtin_string_ends_with")
      return direct_string_ends_with(arg(0), arg(1));
    if (name == "_builtin_string_trim")
      return own(BOX_PTR(lm_str_trim(string(0))));
    if (name == "_builtin_string_to_lower")
      return own(BOX_PTR(lm_str_to_lower(string(0))));
    if (name == "_builtin_string_to_upper")
      return own(BOX_PTR(lm_str_to_upper(string(0))));
    if (name == "_builtin_string_replace")
      return own(BOX_PTR(lm_str_replace(string(0), string(1), string(2))));
    // GPU thread-space intrinsics for `gpu task` bodies compiled into shared
    // modules. State lives on the RegisterVM and is set per-invocation by
    // gpu_dispatch — identical values to the interpreter's emulation.
    if (name == "gpu_thread_id" || name == "gpu_local_id" ||
        name == "gpu_group_id" || name == "gpu_num_groups") {
      const int64_t* coords =
          name == "gpu_local_id" ? vm.gpu_local_id() :
          name == "gpu_group_id" ? vm.gpu_group_id() : vm.gpu_num_groups();
      int64_t x, y, z;
      if (name == "gpu_thread_id") {
        const int64_t* dims = vm.gpu_thread_dims();
        const int64_t* local = vm.gpu_local_id();
        const int64_t* group = vm.gpu_group_id();
        x = group[0] * dims[0] + local[0];
        y = group[1] * dims[1] + local[1];
        z = group[2] * dims[2] + local[2];
      } else {
        x = coords[0]; y = coords[1]; z = coords[2];
      }
      auto* list = lm_list_new();
      lm_list_append(list, make_i64(x));
      lm_list_append(list, make_i64(y));
      lm_list_append(list, make_i64(z));
      return own(BOX_PTR(list));
    }
    if (name == "gpu_sync") return VAL_NIL;
    if (name == "gpu_set_mesh_counts") {
      vm.gpu_set_mesh_counts(as_i64(arg(0)), as_i64(arg(1)));
      return VAL_NIL;
    }
    if (name == "gpu_dispatch") {
      // Nested dispatch from native module code: resolve the callable name,
      // grid dims, and trailing args list, then run the shared dispatch.
      auto name_value = helper(context, static_cast<uint32_t>(Helper::CallableName),
                               arg(0), VAL_NIL, VAL_NIL, nullptr, nullptr, 0);
      std::string task_name;
      try { task_name = string_data(name_value); } catch (...) { task_name.clear(); }
      if (task_name.empty())
        throw std::runtime_error("gpu_dispatch: first argument must be a gpu task function");
      std::vector<LmValue> dispatch_args;
      if (auto* list = object<LmList>(arg(4), TYPE_LIST)) {
        dispatch_args.reserve(list->size);
        for (uint64_t i = 0; i < list->size; ++i) dispatch_args.push_back(list->data[i]);
      } else if (arg(4) != VAL_NIL) {
        dispatch_args.push_back(arg(4));
      }
      if (!vm.native_gpu_dispatch(task_name, as_i64(arg(1)), as_i64(arg(2)), as_i64(arg(3)), dispatch_args))
        throw std::runtime_error("gpu_dispatch: unknown gpu task '" + task_name + "'");
      return VAL_NIL;
    }
    // Fast paths for the pure-memory ffi intrinsics. Text-heavy UI issues
    // hundreds of thousands of these per frame through shared modules;
    // skipping the native_ffi_call round trip (scratch register span +
    // synthetic LIR_Inst + execute_* dispatch) is the difference between
    // ~90ms and ~10ms of text submission. Semantics mirror the execute_*
    // implementations in ops/memory.cpp exactly.
    if (name == "_ffi_ptr_add" || name == "_ffi_ptr_sub" || name == "_ffi_ptr_diff" ||
        name == "_ffi_ptr_align" || name == "_ffi_ptr_is_aligned") {
      void* p1 = ffi_value_to_ptr(arg(0));
      if (name == "_ffi_ptr_is_aligned" && !p1) return VAL_FALSE;
      if (name == "_ffi_ptr_diff") {
        void* p2 = ffi_value_to_ptr(arg(1));
        if (!p1 || !p2) return BOX_INT(0);
        return make_i64(static_cast<int64_t>(static_cast<uint8_t*>(p1) - static_cast<uint8_t*>(p2)));
      }
      if (!p1) return VAL_NIL;
      int64_t offset = as_i64(arg(1));
      if (name == "_ffi_ptr_add")
        return make_i64(static_cast<int64_t>(reinterpret_cast<uintptr_t>(static_cast<uint8_t*>(p1) + offset)));
      if (name == "_ffi_ptr_sub")
        return make_i64(static_cast<int64_t>(reinterpret_cast<uintptr_t>(static_cast<uint8_t*>(p1) - offset)));
      uintptr_t addr = reinterpret_cast<uintptr_t>(p1);
      if (offset <= 0 || (offset & (offset - 1)) != 0)
        return name == "_ffi_ptr_is_aligned" ? VAL_FALSE : VAL_NIL;
      if (name == "_ffi_ptr_is_aligned")
        return (addr % static_cast<uintptr_t>(offset)) == 0 ? VAL_TRUE : VAL_FALSE;
      uintptr_t aligned = (addr + (offset - 1)) & ~(offset - 1);
      return make_i64(static_cast<int64_t>(aligned));
    }
    if ((name == "_ffi_store" || name == "_ffi_load") && count >= 2) {
      const bool is_store = name == "_ffi_store";
      void* ptr = ffi_value_to_ptr(arg(0));
      const int tc = static_cast<int>(as_i64(arg(is_store ? 2 : 1)));
      // Type codes match execute_memory_load/store: 0=I8 1=U8 2=I16 3=U16
      // 4=I32 5=U32 6=I64 7=U64 8=F32 9=F64 10=Ptr. Ptr loads allocate a
      // foreign-ptr box through the VM — those keep the slow path below.
      if (tc != 10) {
      if (!ptr) return VAL_NIL;
      if (is_store) {
        LmValue v = arg(1);
        switch (tc) {
          case 0: *static_cast<int8_t*>(ptr) = static_cast<int8_t>(as_i64(v)); break;
          case 1: *static_cast<uint8_t*>(ptr) = static_cast<uint8_t>(as_i64(v)); break;
          case 2: *static_cast<int16_t*>(ptr) = static_cast<int16_t>(as_i64(v)); break;
          case 3: *static_cast<uint16_t*>(ptr) = static_cast<uint16_t>(as_i64(v)); break;
          case 4: *static_cast<int32_t*>(ptr) = static_cast<int32_t>(as_i64(v)); break;
          case 5: *static_cast<uint32_t*>(ptr) = static_cast<uint32_t>(as_i64(v)); break;
          case 6: *static_cast<int64_t*>(ptr) = as_i64(v); break;
          case 7: *static_cast<uint64_t*>(ptr) = static_cast<uint64_t>(as_i64(v)); break;
          case 8: *static_cast<float*>(ptr) = static_cast<float>(as_float(v)); break;
          case 9: *static_cast<double*>(ptr) = as_float(v); break;
          default: break;
        }
        return VAL_NIL;
      }
      switch (tc) {
        case 0: return BOX_INT(static_cast<int64_t>(*static_cast<int8_t*>(ptr)));
        case 1: return BOX_INT(static_cast<int64_t>(*static_cast<uint8_t*>(ptr)));
        case 2: return BOX_INT(static_cast<int64_t>(*static_cast<int16_t*>(ptr)));
        case 3: return BOX_INT(static_cast<int64_t>(*static_cast<uint16_t*>(ptr)));
        case 4: return BOX_INT(static_cast<int64_t>(*static_cast<int32_t*>(ptr)));
        case 5: return BOX_INT(static_cast<int64_t>(*static_cast<uint32_t*>(ptr)));
        case 6: return make_i64(*static_cast<int64_t*>(ptr));
        case 7: return make_u64(*static_cast<uint64_t*>(ptr));
        case 8: return make_float(static_cast<double>(*static_cast<float*>(ptr)));
        case 9: return make_float(*static_cast<double*>(ptr));
        default: return VAL_NIL;
      }
      }
    }
    if (name == "_ffi_copy" || name == "_ffi_fill" || name == "_ffi_compare") {
      void* d = ffi_value_to_ptr(arg(0));
      int64_t n = as_i64(arg(2));
      if (n <= 0) {
        if (name == "_ffi_compare") return BOX_INT(0);
        return VAL_NIL;
      }
      size_t sz = static_cast<size_t>(n);
      if (name == "_ffi_copy") {
        void* s = ffi_value_to_ptr(arg(1));
        if (d && s) std::memcpy(d, s, sz);
      } else if (name == "_ffi_fill") {
        if (d) std::memset(d, static_cast<int>(as_i64(arg(1))), sz);
      } else {
        void* s = ffi_value_to_ptr(arg(1));
        if (d && s) return BOX_INT(static_cast<int64_t>(std::memcmp(d, s, sz)));
        return BOX_INT(0);
      }
      return VAL_NIL;
    }
    // ffi intrinsics lowered by emit_shared_module: forwarded to the VM's
    // shared execute_* implementations via a scratch register span.
    if (name.size() > 5 && name.compare(0, 5, "_ffi_") == 0) {
      std::vector<RegisterValue> ffi_args;
      ffi_args.reserve(count);
      for (size_t i = 0; i < count; ++i) ffi_args.push_back(args[i]);
      const std::string ffi_op(name.substr(5));
      return own(vm.native_ffi_call(ffi_op.c_str(), ffi_args));
    }
    std::vector<ValuePtr> values;
    for (size_t i = 0; i < count; ++i)
      values.push_back(VM::Register::register_to_value_ptr(args[i]));
    return own(VM::compiler_value_to_backend_value(
        LIR::BuiltinUtils::callBuiltinFunction(std::string(name), values)));
  }
  }
  throw std::runtime_error("Unknown native runtime helper");
}

} // namespace
const Api &host_api() {
  static const Api api{ABI_VERSION,     sizeof(Api), helper,     make_i64,
                       make_float,      as_i64,      as_float,   lm_value_eq,
                       numeric_compare, truthy,      string_data};
  return api;
}
} // namespace LM::Backend::Native
