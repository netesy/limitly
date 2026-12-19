#include "../type_checker.hh"
#include "../module_manager.hh"
#include "../../error/debugger.hh"
#include "../../error/error_catalog.hh"
#include "../../memory/model.hh"
#include "../parser.hh"
#include "../scanner.hh"
#include "../../lir/intrinsic_registry.hh"
#include <memory>
#include <vector>
#include <unordered_map>
#include <string>
#include <set>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <limits>
#include <algorithm>
#include <unordered_set>
#include <fstream>
#include <sstream>

namespace LM {
namespace Frontend {
using namespace LM::Error;

// Pass-2 frame signature resolution, extracted from check_program's resolve_sig so staged
// frame instances (roadmaps.md item 1b) can be adopted mid-check with identical registration.
void TypeChecker::register_frame_signature(const std::string& name,
                                           const std::shared_ptr<LM::Frontend::AST::FrameDeclaration>& frame_decl) {
    if (!frame_decl) return;
    TypeSystem::FrameInfo info;
    info.name = name;
    info.declaration = frame_decl;
    info.implements = frame_decl->implements;
    info.hasInit = (frame_decl->init != nullptr);
    info.hasDeinit = (frame_decl->deinit != nullptr);

    size_t offset = 0;
    for (const auto& field : frame_decl->fields) {
        TypePtr field_type = field->type ? resolve_type_annotation(field->type) : type_system.ANY_TYPE;
        info.fields.push_back({field->name, field_type});
        info.fieldVisibilities[field->name] = field->visibility;
        info.fieldOffsets[field->name] = offset++;
    }
    info.totalFieldSize = offset;

    auto& fd = frame_declarations[name];
    fd.name = name;
    fd.declaration = frame_decl;
    fd.fields = info.fields;
    fd.field_has_default.clear();
    for (const auto& field : frame_decl->fields) {
        fd.field_has_default.push_back({field->name, field->defaultValue != nullptr});
    }

    if (frame_decl->init) {
        std::string init_name = name + ".init";
        FunctionSignature sig;
        sig.name = init_name;
        sig.declaration = frame_decl->init;
        sig.return_type = type_system.NIL_TYPE;
        sig.param_types.push_back(type_system.createFrameType(name));
        for (const auto& p : frame_decl->init->parameters) sig.param_types.push_back(resolve_type_annotation(p.second));
        for (const auto& op : frame_decl->init->optionalParams) sig.param_types.push_back(resolve_type_annotation(op.second.first));
        function_signatures[init_name] = sig;
    }
    for (const auto& m : frame_decl->methods) {
        if (m->isGenericTemplate) continue;
        std::string m_name = name + "." + m->name;
        FunctionSignature sig;
        sig.name = m_name;
        sig.declaration = m;
        sig.return_type = m->returnType ? resolve_type_annotation(m->returnType) : type_system.NIL_TYPE;
        sig.param_types.push_back(type_system.createFrameType(name));
        for (const auto& p : m->parameters) sig.param_types.push_back(resolve_type_annotation(p.second));
        for (const auto& op : m->optionalParams) sig.param_types.push_back(resolve_type_annotation(op.second.first));
        function_signatures[m_name] = sig;
        info.methodSignatures[m->name] = sig.return_type;
    }
    if (frame_decl->deinit) {
        std::string deinit_name = name + ".deinit";
        FunctionSignature sig;
        sig.name = deinit_name;
        sig.declaration = frame_decl->deinit;
        sig.return_type = type_system.NIL_TYPE;
        sig.param_types.push_back(type_system.createFrameType(name));
        function_signatures[deinit_name] = sig;
    }

    type_system.registerFrame(name, info);
    frame_declarations[name].name = info.name;
    frame_declarations[name].declaration = frame_decl;
    frame_declarations[name].fields = info.fields;

    // When this frame belongs to the module currently being checked, mirror the
    // signature under its bare name so unqualified in-module lookups keep working.
    // FrameInfo.name stays canonical (module-qualified) so types built from it do
    // not collide with same-named frames in other modules.
    size_t last_dot = name.find_last_of('.');
    if (last_dot != std::string::npos && !current_module_name.empty() &&
        current_module_name != "root" && name.substr(0, last_dot) == current_module_name) {
        std::string bare = name.substr(last_dot + 1);
        if (!bare.empty() && frame_declarations.find(bare) == frame_declarations.end()) {
            auto& bfd = frame_declarations[bare];
            bfd.name = name;
            bfd.declaration = frame_decl;
            bfd.fields = info.fields;
            bfd.field_has_default = fd.field_has_default;
            if (frame_decl->init) {
                FunctionSignature bsig = function_signatures[name + ".init"];
                bsig.name = bare + ".init";
                function_signatures[bare + ".init"] = bsig;
            }
            for (const auto& m : frame_decl->methods) {
                FunctionSignature msig = function_signatures[name + "." + m->name];
                msig.name = bare + "." + m->name;
                function_signatures[bare + "." + m->name] = msig;
            }
            if (frame_decl->deinit) {
                FunctionSignature dsig = function_signatures[name + ".deinit"];
                dsig.name = bare + ".deinit";
                function_signatures[bare + ".deinit"] = dsig;
            }
            TypeSystem::FrameInfo binfo = info;
            binfo.name = name;
            type_system.registerFrame(bare, binfo);
        }
    }
}

bool TypeChecker::check_program(std::shared_ptr<LM::Frontend::AST::Program> program) {
    if (!program) {
        add_error("Null program provided");
        return false;
    }
    
    current_program_ = program;  // Store for import handling

    // Pre-register staged functions so calls to them (even before the declaration in
    // program order) can be folded at compile time.
    staged_functions_.clear();
    for (const auto& st : program->statements) {
        if (auto fd = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(st)) {
            if (fd->isStaged) staged_functions_[fd->name] = fd;
        }
    }

    // Pre-register staged frame templates (roadmaps.md item 1b) so a type-position request
    // `Name(args)` resolves even when the template is declared later in program order.
    // Instances from a previous check must not leak: this checker may be re-run on a re-parsed AST.
    staged_frame_templates_.clear();
    generated_staged_frames_.clear();
    staged_frame_depth_ = 0;
    for (const auto& st : program->statements) {
        if (auto fr = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(st)) {
            if (fr->isStaged) register_staged_frame_template(fr->name, fr);
        } else if (auto tr = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(st)) {
            if (tr->isStaged) register_staged_trait_template(tr->name, tr);
        }
    }
    
    Debugger::resetError();
    errors.clear();
    current_scope = std::make_unique<Scope>();

    // PASS -1: Basic Type Discovery (Pre-registration)
    auto register_custom_type = [&](const std::string& name, const std::shared_ptr<LM::Frontend::AST::Statement>& stmt) {
        if (auto enum_decl = std::dynamic_pointer_cast<LM::Frontend::AST::EnumDeclaration>(stmt)) {
            EnumType enumTypeInfo;
            enumTypeInfo.name = name;
            for (const auto& variant : enum_decl->variants) {
                std::vector<TypePtr> associated;
                for (const auto& t : variant.second) {
                    // Try to resolve type annotation - may fail if forward reference, but that's OK
                    try {
                        TypePtr resolved = resolve_type_annotation(t);
                        if (resolved) associated.push_back(resolved);
                    } catch (...) {
                        // If resolution fails, leave empty - will be filled in Pass 2
                    }
                }
                enumTypeInfo.addVariant(variant.first, associated);
            }
            TypePtr enumType = std::make_shared<::Type>(TypeTag::Enum, enumTypeInfo);
            type_system.addUserDefinedType(name, enumType);

            // Register variants in global scope (qualified only) and track ownership
            for (const auto& variant : enum_decl->variants) {
                std::string qualified = name + "." + variant.first;
                variant_owners[variant.first].push_back(enumType);
                
                if (variant.second.empty()) {
                    variable_types[qualified] = enumType;
                    FunctionSignature sig;
                    sig.name = variant.first;
                    sig.return_type = enumType;
                    function_signatures[qualified] = sig;
                } else {
                    std::vector<TypePtr> paramTypes;
                    for (const auto& t : variant.second) paramTypes.push_back(type_system.ANY_TYPE);
                    TypePtr constructorType = type_system.createFunctionType(paramTypes, enumType);
                    variable_types[qualified] = constructorType;
                    FunctionSignature sig;
                    sig.name = variant.first;
                    sig.param_types = paramTypes;
                    sig.return_type = enumType;
                    function_signatures[qualified] = sig;
                }
            }
        } else if (auto type_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TypeDeclaration>(stmt)) {
            // Type declarations are aliases and should not be pre-registered as Any.
            // They will be resolved to their concrete underlying type in Pass 2.
        } else if (auto frame_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) {
            // A staged frame template is not a frame: the name becomes usable only through
            // instantiation requests (`Name(args)`), never as a bare type.
            if (frame_decl->isStaged) {
                register_staged_frame_template(name, frame_decl);
                return;
            }
            type_system.addUserDefinedType(name, type_system.createFrameType(name));
        }
    };

    for (const auto& stmt : program->statements) {
        std::string name;
        if (auto frame = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) name = frame->name;
        else if (auto trait = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt)) name = trait->name;
        else if (auto enm = std::dynamic_pointer_cast<LM::Frontend::AST::EnumDeclaration>(stmt)) name = enm->name;
        else if (auto type_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TypeDeclaration>(stmt)) name = type_decl->name;
        if (!name.empty()) register_custom_type(name, stmt);
    }
    for (const auto& [name, stmt] : program->imported_symbols) {
        register_custom_type(name, stmt);
    }

    // PASS 0: Module Resolution and Type Checking
    if (is_root) {
        auto& manager = ModuleManager::getInstance();
        // manager.clear(); // Removed to prevent infinite recursion
        // manager.resolve_all(program, "root"); // Handled by factory or initial call
        if (manager.has_circular_dependencies()) {
            add_error("Circular dependency detected in modules");
        }

        // Type check all loaded modules recursively
        auto all_modules = manager.get_all_modules();
        std::vector<std::string> topo_order = manager.get_topological_order();

        for (const auto& path : topo_order) {
            if (path == "root") continue; // Skip root module recursion
            auto it = all_modules.find(path);
            if (it == all_modules.end()) continue;
            auto module = it->second;
            if (module && !module->is_checked) {
                module->is_checked = true;
                TypeChecker checker(this->type_system, this->symbol_db_);
                checker.set_verification_policy(verification_policy_);
                checker.is_root = false; // Submodules are not root checkers
                TypeCheckerFactory::register_builtin_functions(checker);
                checker.set_source_context(module->source, module->path);
                checker.current_module_name = path;
                if (!checker.check_program(module->ast)) {
                    add_error("Failed to type check module: " + path);
                    failed_modules.insert(path);
                    size_t last_dot = path.find_last_of('.');
                    if (last_dot != std::string::npos) {
                        failed_modules.insert(path.substr(0, last_dot));
                    }
                    for (const auto& err : checker.get_errors()) {
                        std::cerr << "  Module [" << path << "] local error: " << err << std::endl;
                    }
                }

                // Share this module's compile-time constants so `alias.CONST`
                // expressions in dependent modules can fold (each module is
                // checked by a separate TypeChecker instance).
                ModuleManager::getInstance().record_module_constants(path, checker.constant_ints, checker.constant_doubles);

                // Keep the module's staged fns reachable for cross-module compile-time
                // folding: `mod.staged_fn(args)` at a call site, and bare staged callees
                // inside this module's own staged bodies.
                for (const auto& [sname, sdecl] : checker.staged_functions_) {
                    module_staged_functions_[path][sname] = sdecl;
                    staged_fn_modules_[sdecl.get()] = path;
                }

                std::unordered_set<std::string> module_declared_names;
                if (module && module->ast) {
                    for (const auto& stmt : module->ast->statements) {
                        if (auto f = dynamic_cast<LM::Frontend::AST::FunctionDeclaration*>(stmt.get())) module_declared_names.insert(f->name);
                        else if (auto fr = dynamic_cast<LM::Frontend::AST::FrameDeclaration*>(stmt.get())) module_declared_names.insert(fr->name);
                        else if (auto v = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(stmt.get())) module_declared_names.insert(v->name);
                        else if (auto t = dynamic_cast<LM::Frontend::AST::TraitDeclaration*>(stmt.get())) module_declared_names.insert(t->name);
                        else if (auto e = dynamic_cast<LM::Frontend::AST::EnumDeclaration*>(stmt.get())) module_declared_names.insert(e->name);
                        else if (auto td = dynamic_cast<LM::Frontend::AST::TypeDeclaration*>(stmt.get())) module_declared_names.insert(td->name);
                    }
                }
                if (module) {
                    for (const auto& reexp : module->reexports) {
                        if (auto f = dynamic_cast<LM::Frontend::AST::FunctionDeclaration*>(reexp.get())) module_declared_names.insert(f->name);
                        else if (auto fr = dynamic_cast<LM::Frontend::AST::FrameDeclaration*>(reexp.get())) module_declared_names.insert(fr->name);
                        else if (auto v = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(reexp.get())) module_declared_names.insert(v->name);
                        else if (auto t = dynamic_cast<LM::Frontend::AST::TraitDeclaration*>(reexp.get())) module_declared_names.insert(t->name);
                        else if (auto e = dynamic_cast<LM::Frontend::AST::EnumDeclaration*>(reexp.get())) module_declared_names.insert(e->name);
                        else if (auto td = dynamic_cast<LM::Frontend::AST::TypeDeclaration*>(reexp.get())) module_declared_names.insert(td->name);
                    }
                }

                auto is_declared_symbol = [&](const std::string& sym_name) -> bool {
                    if (sym_name.starts_with(path + ".")) return false;
                    size_t dot_pos = sym_name.find('.');
                    std::string base = (dot_pos != std::string::npos) ? sym_name.substr(0, dot_pos) : sym_name;
                    return module_declared_names.count(base) > 0;
                };

                for (const auto& [name, info] : checker.frame_declarations) {
                    bool decl = is_declared_symbol(name);
                    if (decl || name.starts_with(path + ".")) {
                        this->frame_declarations[name] = info;
                        TypePtr existing_t = checker.type_system.getType(name);
                        TypePtr ft = (existing_t && existing_t->tag == TypeTag::Frame) ? existing_t : this->type_system.createFrameType(name);
                        this->type_system.addUserDefinedType(name, ft);
                    }
                    if (decl) {
                        // `path.name` may be a facade spelling for a re-exported
                        // symbol; the canonical identity lives in the defining
                        // module. Keep the facade key for lookups but store the
                        // canonical FrameInfo/FrameType so all spellings share one
                        // type identity.
                        const std::string facade_name = path + "." + name;
                        const std::string canon_name = manager.canonical_symbol(facade_name);
                        FrameInfo info_copy = info;
                        info_copy.name = canon_name;
                        this->frame_declarations[facade_name] = info_copy;
                        if (canon_name != facade_name) {
                            this->frame_declarations[canon_name] = info_copy;
                        }
                        TypePtr canon_t = this->type_system.getType(canon_name);
                        if (!canon_t || canon_t->tag != TypeTag::Frame) {
                            canon_t = this->type_system.createFrameType(canon_name);
                        }
                        this->type_system.addUserDefinedType(canon_name, canon_t);
                        if (canon_name != facade_name) {
                            this->type_system.addUserDefinedType(facade_name, canon_t);
                        }
                    }
                }
                for (const auto& [name, info] : checker.trait_declarations) {
                    bool decl = is_declared_symbol(name);
                    if (decl || name.starts_with(path + ".")) {
                        this->trait_declarations[name] = info;
                        TypePtr trait_type = std::make_shared<::Type>(TypeTag::Trait, TraitType{name, {}, {}});
                        this->type_system.addUserDefinedType(name, trait_type);
                    }
                    if (decl) {
                        const std::string facade_name = path + "." + name;
                        const std::string canon_name = manager.canonical_symbol(facade_name);
                        TraitInfo info_copy = info;
                        info_copy.name = canon_name;
                        this->trait_declarations[facade_name] = info_copy;
                        if (canon_name != facade_name) {
                            this->trait_declarations[canon_name] = info_copy;
                        }
                        TypePtr trait_path = std::make_shared<::Type>(TypeTag::Trait, TraitType{canon_name, {}, {}});
                        this->type_system.addUserDefinedType(canon_name, trait_path);
                        if (canon_name != facade_name) {
                            this->type_system.addUserDefinedType(facade_name, trait_path);
                        }
                    }
                }
                for (const auto& [name, sig] : checker.function_signatures) {
                    if (!sig.declaration) continue;
                    bool decl = is_declared_symbol(name);
                    if (decl || name.starts_with(path + ".")) {
                        this->function_signatures[name] = sig;
                    }
                    if (decl) {
                        const std::string facade_name = path + "." + name;
                        const std::string canon_name = manager.canonical_symbol(facade_name);
                        FunctionSignature sig_copy = sig;
                        sig_copy.name = canon_name;
                        this->function_signatures[facade_name] = sig_copy;
                        if (canon_name != facade_name) {
                            this->function_signatures[canon_name] = sig_copy;
                        }
                    }
                }
                for (const auto& [name, type] : checker.variable_types) {
                    if (type != nullptr) {
                        bool decl = is_declared_symbol(name);
                        if (decl || name.starts_with(path + ".")) {
                            this->variable_types[name] = type;
                        }
                        if (decl) {
                            const std::string facade_name = path + "." + name;
                            const std::string canon_name = manager.canonical_symbol(facade_name);
                            this->variable_types[facade_name] = type;
                            if (canon_name != facade_name) {
                                this->variable_types[canon_name] = type;
                            }
                        }
                    }
                }
                for (const auto& [name, type] : checker.type_system.getUserDefinedTypes()) {
                    if (type && type->tag != TypeTag::Any && type->tag != TypeTag::Nil) {
                        bool decl = is_declared_symbol(name);
                        if (decl || name.starts_with(path + ".")) {
                            this->type_system.addUserDefinedType(name, type);
                        }
                        if (decl) {
                            // Bare names are shared across every module in this checker, so the
                            // entry under `name` may belong to a different module that declared a
                            // same-named symbol (two modules may each export a `Writer`). The
                            // frame/trait loops above already register `path.name` with this
                            // module's own kind; re-keying a foreign entry here would clobber it.
                            const std::string qname = manager.canonical_symbol(path + "." + name);
                            const auto& defined = this->type_system.getUserDefinedTypes();
                            if (defined.find(qname) == defined.end()) {
                                this->type_system.addUserDefinedType(qname, type);
                            }
                            const std::string facade_qname = path + "." + name;
                            if (facade_qname != qname && defined.find(facade_qname) == defined.end()) {
                                this->type_system.addUserDefinedType(facade_qname, type);
                            }
                        }
                    }
                }
                for (const auto& [name, type] : checker.type_system.getTypeAliases()) {
                    if (type && type->tag != TypeTag::Any && type->tag != TypeTag::Nil) {
                        bool decl = is_declared_symbol(name);
                        if (decl || name.starts_with(path + ".")) {
                            this->type_system.registerTypeAlias(name, type);
                        }
                        if (decl) {
                            const std::string facade_name = path + "." + name;
                            const std::string canon_name = manager.canonical_symbol(facade_name);
                            this->type_system.registerTypeAlias(facade_name, type);
                            if (canon_name != facade_name) {
                                this->type_system.registerTypeAlias(canon_name, type);
                            }
                        }
                    }
                }
                if (module) {
                    for (const auto& [exp_name, orig_name] : module->reexport_orig_names) {
                        const std::string facade_q = path + "." + exp_name;
                        const std::string canon_q = manager.canonical_symbol(facade_q);
                        if (this->function_signatures.count(canon_q)) {
                            this->function_signatures[facade_q] = this->function_signatures[canon_q];
                            this->function_signatures[facade_q].name = facade_q;
                        }
                        if (this->variable_types.count(canon_q)) {
                            this->variable_types[facade_q] = this->variable_types[canon_q];
                        }
                        if (this->frame_declarations.count(canon_q)) {
                            this->frame_declarations[facade_q] = this->frame_declarations[canon_q];
                        }
                        auto udt = this->type_system.getUserDefinedTypes();
                        if (udt.count(canon_q)) {
                            this->type_system.addUserDefinedType(facade_q, udt[canon_q]);
                        }
                    }
                }
                // Do not merge a dependency module's lexical import aliases into the
                // importing/root checker. Aliases are scoped to the source file that
                // declares the import; leaking them globally makes unrelated modules
                // resolve through one another and weakens module namespace isolation.
            }
        }
    }

    for (size_t si = 0; si < program->statements.size(); ++si) {
        auto stmt = program->statements[si];
        if (auto mod_decl = std::dynamic_pointer_cast<LM::Frontend::AST::ModuleDeclaration>(stmt)) {
            check_module_declaration(mod_decl);
        } else if (auto import_stmt = std::dynamic_pointer_cast<LM::Frontend::AST::ImportStatement>(stmt)) {
            check_import_statement(import_stmt);
        }
    }

    // PASS 1: Name Registration (including inlined symbols)
    auto register_name = [&](std::string name, const std::shared_ptr<LM::Frontend::AST::Statement>& stmt) {
        if (auto frame_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) {
            name = canonical_symbol_name(name, stmt);
            if (frame_decl->isStaged) {
                // Imported templates become requestable under their qualified name too.
                register_staged_frame_template(name, frame_decl);
                return;
            }
            TypePtr ft = type_system.createFrameType(name);
            type_system.addUserDefinedType(name, ft);
            // Keep a bare-name alias pointing at the canonical type for the
            // module's own frames so unqualified lookups stay unambiguous.
            size_t ld = name.find_last_of('.');
            if (ld != std::string::npos && !current_module_name.empty() &&
                current_module_name != "root" && name.substr(0, ld) == current_module_name) {
                type_system.addUserDefinedType(name.substr(ld + 1), ft);
            }
        } else if (auto trait_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt)) {
            if (trait_decl->isStaged) {
                register_staged_trait_template(name, trait_decl);
                return;
            }
            TypePtr trait_type = std::make_shared<::Type>(TypeTag::Trait, TraitType{name, {}, {}});
            type_system.addUserDefinedType(name, trait_type);
        }
    };

    for (size_t si = 0; si < program->statements.size(); ++si) {
        auto stmt = program->statements[si];
        std::string name;
        if (auto frame = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) name = frame->name;
        else if (auto trait = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt)) name = trait->name;
        else if (auto enm = std::dynamic_pointer_cast<LM::Frontend::AST::EnumDeclaration>(stmt)) name = enm->name;
        if (!name.empty()) register_name(name, stmt);
    }
    for (const auto& [name, stmt] : program->imported_symbols) {
        register_name(name, stmt);
    }

    // PASS 2: Signature Resolution (including inlined symbols)
    auto resolve_sig = [&](const std::string& name, const std::shared_ptr<LM::Frontend::AST::Statement>& stmt) {
        if (auto frame_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) {
            // Templates carry unbound meta-parameters: there is no signature to resolve.
            if (frame_decl->isStaged) return;
            register_frame_signature(canonical_symbol_name(name, stmt), frame_decl);

        } else if (auto trait_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt)) {
            if (trait_decl->isStaged) return;
            TypeSystem::TraitInfo info;
            info.name = name;
            info.declaration = trait_decl;
            info.extends = trait_decl->extends;
            for (const auto& m : trait_decl->methods) {
                std::string m_name = name + "." + m->name;
                FunctionSignature sig;
                sig.name = m_name;
                sig.return_type = m->returnType ? resolve_type_annotation(m->returnType.value()) : type_system.NIL_TYPE;
                sig.param_types.push_back(type_system.ANY_TYPE);
                for (const auto& p : m->params) sig.param_types.push_back(resolve_type_annotation(p.second));
                function_signatures[m_name] = sig;
                info.methodSignatures[m->name] = sig.return_type;
            }
            type_system.registerTrait(name, info);
            // Also populate the conformance registry here: PASS 2 resolves global var
            // annotations, and a staged frame instantiated from one may carry a `: Trait`
            // clause whose conformance is verified inline -- before PASS 3's
            // check_trait_declaration would otherwise register it.
            TraitInfo chk_ti;
            chk_ti.name = name;
            chk_ti.extends = trait_decl->extends;
            chk_ti.declaration = trait_decl;
            trait_declarations[name] = chk_ti;
        } else if (auto func_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(stmt)) {
            if (func_decl->isGenericTemplate) {
                std::string canon = canonical_symbol_name(name, stmt);
                generic_fn_templates_[canon] = func_decl;
                if (canon != name) generic_fn_templates_[name] = func_decl;
                return;
            }
            if (function_signatures.count(name) && function_signatures[name].return_type && function_signatures[name].return_type->tag != TypeTag::Any) {
                return;
            }
            FunctionSignature sig;
            sig.name = name;
            if (func_decl->name == "main") {
                 sig.return_type = type_system.INT64_TYPE;
            } else {
                 sig.return_type = func_decl->returnType ? resolve_type_annotation(func_decl->returnType.value()) : type_system.NIL_TYPE;
            }
            sig.declaration = func_decl;
            sig.can_fail = func_decl->canFail || func_decl->throws;
            sig.error_types = func_decl->declaredErrorTypes;
            for (const auto& p : func_decl->params) {
                sig.param_types.push_back(resolve_type_annotation(p.second));
                sig.optional_params.push_back(false);
            }
            for (const auto& op : func_decl->optionalParams) {
                sig.param_types.push_back(resolve_type_annotation(op.second.first));
                sig.optional_params.push_back(true);
            }
            function_signatures[name] = sig;
            
            std::vector<std::string> param_names;
            std::vector<bool> has_defaults;
            for (const auto& p : func_decl->params) {
                param_names.push_back(p.first);
                has_defaults.push_back(false);
            }
            for (const auto& op : func_decl->optionalParams) {
                param_names.push_back(op.first);
                has_defaults.push_back(op.second.second != nullptr);
            }
            TypePtr func_type = type_system.createFunctionType(param_names, sig.param_types, sig.return_type, has_defaults);
            variable_types[name] = func_type;
            declare_variable(name, func_type);
        } else if (auto var_decl = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(stmt)) {
            TypePtr var_type = (var_decl->type && var_decl->type.value()) ? resolve_type_annotation(var_decl->type.value()) : type_system.ANY_TYPE;
            if (var_decl->initializer) {
                if (auto var_init = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(var_decl->initializer)) {
                    if (import_aliases.count(var_init->name)) {
                        std::string target_mod = import_aliases[var_init->name];
                        import_aliases[name] = target_mod;
                        var_type = type_system.createFrameType(name);
                    }
                }
            }
            declare_variable(name, var_type);
        } else if (auto enum_decl = std::dynamic_pointer_cast<LM::Frontend::AST::EnumDeclaration>(stmt)) {
            check_enum_declaration(enum_decl);
        } else if (auto type_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TypeDeclaration>(stmt)) {
            check_type_declaration(type_decl);
        }
    };

    // Index-based: resolving signatures/vars can instantiate staged frames mid-pass,
    // appending to `program->statements` and invalidating range iterators.
    const size_t n_pass2 = program->statements.size();
    for (size_t si = 0; si < n_pass2; ++si) {
        auto stmt = program->statements[si];
        std::string name;
        if (auto frame = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) name = frame->name;
        else if (auto trait = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt)) name = trait->name;
        else if (auto func = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(stmt)) name = func->name;
        else if (auto enm = std::dynamic_pointer_cast<LM::Frontend::AST::EnumDeclaration>(stmt)) name = enm->name;
        else if (auto var_decl = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(stmt)) name = var_decl->name;
        else if (auto type_decl = std::dynamic_pointer_cast<LM::Frontend::AST::TypeDeclaration>(stmt)) name = type_decl->name;
        if (!name.empty()) resolve_sig(name, stmt);
    }
    for (const auto& [name, stmt] : program->imported_symbols) {
        if (!function_signatures.count(name) && !frame_declarations.count(name)) {
            resolve_sig(name, stmt);
        }
    }

    // PASS 2.5: Global Scope Population
    // Register built-in and already-discovered symbols in the global scope
    for (const auto& pair : function_signatures) {
        TypePtr type = nullptr;
        auto vt_it = variable_types.find(pair.first);
        if (vt_it != variable_types.end()) {
            type = vt_it->second;
        } else {
            type = type_system.createFunctionType(pair.second.param_types, pair.second.return_type);
        }
        declare_variable(pair.first, type);
    }

    // PASS 3: Body Verification (local and inlined symbols)
    // We only verify statements in the current program.
    // Imported symbols were already verified in their own module's type-check pass.
    // Index-based: answering a staged frame request (item 1b) appends the synthesized frame
    // to `statements` mid-pass; those carry isGenerated and were fully checked on adoption.
    // Infer purity before body type-checking so pure functions can be used in staged/const contexts.
    compute_purity(program);
    for (size_t si = 0; si < program->statements.size(); ++si) {
        auto stmt = program->statements[si];
        if (auto fr = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(stmt)) {
            if (fr->isGenerated) continue;
        }
        check_statement(stmt);
    }
    

    if (is_root && !Debugger::hasError()) {
        std::set<std::string> intrinsics;
        for (const auto& [name, signature] : function_signatures) if (!signature.declaration) intrinsics.insert(name);
        auto facts = Memory::analyze_ownership(program, intrinsics);
        for (const auto& error : facts->errors) {
            int error_line = 0;
            const std::string prefix = "Ownership error at line ";
            size_t pos = error.find(prefix);
            if (pos != std::string::npos) {
                size_t start = pos + prefix.size();
                size_t end = error.find(':', start);
                if (end != std::string::npos) {
                    try { error_line = std::stoi(error.substr(start, end - start)); } catch (...) { error_line = 0; }
                }
            }
            add_error(error, error_line);
        }
    }
    // Effect (purity) tracking: classify and propagate purity through the call graph.
    compute_purity(program);

    program->inferred_type = type_system.NIL_TYPE;
    return !Debugger::hasError();
}

static bool is_builtin_pure(const std::string& name) {
    // Classification of builtins as pure (no observable side effects).
    static const std::unordered_set<std::string> pure_exact = {
        "len", "abs", "min", "max", "sqrt", "pow", "floor", "ceil", "round",
        "str", "int", "float", "bool", "concat", "substring", "trim", "upper", "lower",
        "append", "pop", "push", "sort", "reverse", "copy", "clone",
        "hash", "crc32", "md5", "sha1", "sha256",
        "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "log", "log10", "exp",
        "typeof", "is_nil", "is_error", "is_success"
    };
    if (pure_exact.count(name)) return true;
    static const char* pure_prefixes[] = { "math_", "str_", "list_", "dict_", "array_", "vec_" };
    for (const char* pfx : pure_prefixes) {
        if (name.rfind(pfx, 0) == 0) return true;
    }
    // Known impure builtins (I/O, mutation of global state, concurrency, etc.)
    static const std::unordered_set<std::string> impure_exact = {
        "print", "println", "input", "assert", "panic", "exit",
        "sleep", "yield", "spawn", "send", "recv", "channel",
        "read_file", "write_file", "open", "close", "flush",
        "random", "rand", "time", "now", "clock"
    };
    if (impure_exact.count(name)) return false;
    // Unknown builtin: conservatively impure.
    return false;
}

static std::set<std::string> builtin_effects(const std::string& name) {
    std::set<std::string> out;
    static const std::unordered_set<std::string> io = {"print","println","input","read_file","write_file","open","close","flush"};
    static const std::unordered_set<std::string> conc = {"spawn","send","recv","channel","sleep","yield"};
    static const std::unordered_set<std::string> nondet = {"random","rand","time","now","clock"};
    static const std::unordered_set<std::string> ctl = {"assert","panic","exit"};
    if (io.count(name)) out.insert("io");
    else if (conc.count(name)) out.insert("concurrency");
    else if (nondet.count(name)) out.insert("nondeterministic");
    else if (ctl.count(name)) out.insert("control");
    else if (!is_builtin_pure(name)) out.insert("impure");
    return out;
}

static std::vector<std::string> derive_capabilities(const std::set<std::string>& effects) {
    std::set<std::string> caps;
    for (const auto& e : effects) {
        if (e == "io") caps.insert("filesystem");
        else if (e == "concurrency") caps.insert("concurrency");
        else if (e == "unsafe") caps.insert("unsafe");
    }
    return std::vector<std::string>(caps.begin(), caps.end());
}

void TypeChecker::compute_purity(std::shared_ptr<LM::Frontend::AST::Program> program) {
    if (!program) return;

    // Collect functions in this program.
    std::unordered_map<std::string, std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>> funcs;
    for (const auto& st : program->statements) {
        if (auto fd = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(st)) {
            funcs[fd->name] = fd;
        }
    }

    // Helper: collect local variable names declared in a function body.
    auto collect_locals = [](const std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>& f) {
        std::unordered_set<std::string> locals;
        if (!f || !f->body) return locals;
        for (const auto& p : f->params) locals.insert(p.first);
        for (const auto& op : f->optionalParams) locals.insert(op.first);
        // Walk body for var declarations.
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Statement>&)> walk =
            [&](const std::shared_ptr<LM::Frontend::AST::Statement>& s) {
                if (!s) return;
                if (auto v = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(s)) {
                    locals.insert(v->name);
                } else if (auto b = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(s)) {
                    for (auto& x : b->statements) walk(x);
                } else if (auto i = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(s)) {
                    walk(i->thenBranch); if (i->elseBranch) walk(i->elseBranch);
                } else if (auto w = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(s)) {
                    walk(w->body);
                } else if (auto f2 = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(s)) {
                    if (f2->initializer) walk(f2->initializer);
                    walk(f2->body);
                }
            };
        for (auto& s : f->body->statements) walk(s);
        return locals;
    };

    // Need a way to know if a name is a builtin. Use function_signatures with null declaration.
    auto is_builtin = [&](const std::string& name) {
        auto it = function_signatures.find(name);
        return it != function_signatures.end() && !it->second.declaration;
    };

    // Direct impurity check for a function body (ignoring callee purity).
    auto body_impure = [&](const std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>& f,
                          const std::unordered_set<std::string>& locals,
                          std::set<std::string>* deps_out,
                          std::set<std::string>* effects_out) -> bool {
        if (!f || !f->body) return false;
        bool impure = false;
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Expression>&)> scan_expr;
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Statement>&)> scan_stmt;
        scan_expr = [&](const std::shared_ptr<LM::Frontend::AST::Expression>& e) {
            if (!e || impure) return;
            if (auto call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(e)) {
                if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(call->callee)) {
                    if (is_builtin(var->name)) {
                        if (!is_builtin_pure(var->name)) {
                            impure = true;
                            if (effects_out) {
                                if (var->name == "print" || var->name == "println" || var->name == "input") effects_out->insert("io");
                                else if (var->name == "read_file" || var->name == "write_file" || var->name == "open" || var->name == "close" || var->name == "flush") effects_out->insert("io");
                                else if (var->name == "spawn" || var->name == "send" || var->name == "recv" || var->name == "channel" || var->name == "sleep" || var->name == "yield") effects_out->insert("concurrency");
                                else if (var->name == "random" || var->name == "rand" || var->name == "time" || var->name == "now" || var->name == "clock") effects_out->insert("nondeterministic");
                                else effects_out->insert("impure");
                            }
                            return;
                        }
                    } else if (deps_out) {
                        deps_out->insert(var->name);
                    }
                } else                     if (std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(call->callee)) { impure = true; if (effects_out) effects_out->insert("mutates"); return; } else {
                    impure = true; return;
                }
                for (auto& a : call->arguments) scan_expr(a);
                for (auto& [k, v] : call->namedArgs) scan_expr(v);
            } else if (auto bin = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(e)) {
                scan_expr(bin->left); scan_expr(bin->right);
            } else if (auto un = std::dynamic_pointer_cast<LM::Frontend::AST::UnaryExpr>(e)) {
                scan_expr(un->right);
            } else if (auto asg = std::dynamic_pointer_cast<LM::Frontend::AST::AssignExpr>(e)) {
                if (!asg->name.empty()) {
                    if (locals.count(asg->name) == 0) { impure = true; if (effects_out) effects_out->insert("mutates"); return; }
                } else { impure = true; return; }
                scan_expr(asg->object); scan_expr(asg->index); scan_expr(asg->value);
            } else if (auto grp = std::dynamic_pointer_cast<LM::Frontend::AST::GroupingExpr>(e)) {
                scan_expr(grp->expression);
            } else if (auto cast = std::dynamic_pointer_cast<LM::Frontend::AST::CastExpr>(e)) {
                scan_expr(cast->expression);
            } else if (auto idx = std::dynamic_pointer_cast<LM::Frontend::AST::IndexExpr>(e)) {
                scan_expr(idx->object); scan_expr(idx->index);
            } else if (auto mem = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(e)) {
                scan_expr(mem->object);
            } else if (auto lst = std::dynamic_pointer_cast<LM::Frontend::AST::ListExpr>(e)) {
                for (auto& x : lst->elements) scan_expr(x);
            } else if (auto tup = std::dynamic_pointer_cast<LM::Frontend::AST::TupleExpr>(e)) {
                for (auto& x : tup->elements) scan_expr(x);
            } else if (auto dct = std::dynamic_pointer_cast<LM::Frontend::AST::DictExpr>(e)) {
                for (auto& kv : dct->entries) { scan_expr(kv.first); scan_expr(kv.second); }
            } else if (auto interp = std::dynamic_pointer_cast<LM::Frontend::AST::InterpolatedStringExpr>(e)) {
                for (auto& part : interp->parts) {
                    if (std::holds_alternative<std::shared_ptr<LM::Frontend::AST::Expression>>(part))
                        scan_expr(std::get<std::shared_ptr<LM::Frontend::AST::Expression>>(part));
                }
            } else if (auto rng = std::dynamic_pointer_cast<LM::Frontend::AST::RangeExpr>(e)) {
                scan_expr(rng->start); scan_expr(rng->end); scan_expr(rng->step);
            } else if (auto fall = std::dynamic_pointer_cast<LM::Frontend::AST::FallibleExpr>(e)) {
                scan_expr(fall->expression); if (fall->elseHandler) scan_stmt(fall->elseHandler);
            } else if (auto ok = std::dynamic_pointer_cast<LM::Frontend::AST::OkConstructExpr>(e)) {
                scan_expr(ok->value);
            } else if (auto err = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorConstructExpr>(e)) {
                for (auto& a : err->arguments) scan_expr(a);
            } else if (auto obj = std::dynamic_pointer_cast<LM::Frontend::AST::ObjectLiteralExpr>(e)) {
                for (auto& kv : obj->properties) scan_expr(kv.second);
            } else if (auto fi = std::dynamic_pointer_cast<LM::Frontend::AST::FrameInstantiationExpr>(e)) {
                for (auto& a : fi->positionalArgs) scan_expr(a);
                for (auto& kv : fi->namedArgs) scan_expr(kv.second);
            } else if (auto lam = std::dynamic_pointer_cast<LM::Frontend::AST::LambdaExpr>(e)) {
                if (lam->body) scan_stmt(lam->body);
            } else if (auto st = std::dynamic_pointer_cast<LM::Frontend::AST::StagedExpr>(e)) {
                scan_expr(st->expression); if (st->block) scan_stmt(st->block);
            }
        };
        scan_stmt = [&](const std::shared_ptr<LM::Frontend::AST::Statement>& s) {
            if (!s || impure) return;
            if (auto es = std::dynamic_pointer_cast<LM::Frontend::AST::ExprStatement>(s)) {
                scan_expr(es->expression);
            } else if (auto vd = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(s)) {
                scan_expr(vd->initializer);
            } else if (auto dd = std::dynamic_pointer_cast<LM::Frontend::AST::DestructuringDeclaration>(s)) {
                scan_expr(dd->initializer);
            } else if (auto b = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(s)) {
                for (auto& x : b->statements) scan_stmt(x);
            } else if (auto i = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(s)) {
                scan_expr(i->condition); scan_stmt(i->thenBranch); if (i->elseBranch) scan_stmt(i->elseBranch);
            } else if (auto w = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(s)) {
                scan_expr(w->condition); scan_stmt(w->body);
            } else if (auto f2 = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(s)) {
                if (f2->initializer) scan_stmt(f2->initializer);
                if (f2->condition) scan_expr(f2->condition);
                if (f2->increment) scan_expr(f2->increment);
                scan_stmt(f2->body);
            } else if (auto it = std::dynamic_pointer_cast<LM::Frontend::AST::IterStatement>(s)) {
                scan_expr(it->iterable); scan_stmt(it->body);
            } else if (auto r = std::dynamic_pointer_cast<LM::Frontend::AST::ReturnStatement>(s)) {
                if (r->value) scan_expr(r->value);
            } else if (auto u = std::dynamic_pointer_cast<LM::Frontend::AST::UnsafeStatement>(s)) {
                if (effects_out) effects_out->insert("unsafe");
                scan_stmt(u->body);
            } else if (auto par = std::dynamic_pointer_cast<LM::Frontend::AST::ParallelStatement>(s)) {
                impure = true; if (effects_out) effects_out->insert("concurrency"); return;
            } else if (auto conc = std::dynamic_pointer_cast<LM::Frontend::AST::ConcurrentStatement>(s)) {
                impure = true; if (effects_out) effects_out->insert("concurrency"); return;
            } else if (auto task = std::dynamic_pointer_cast<LM::Frontend::AST::TaskStatement>(s)) {
                impure = true; if (effects_out) effects_out->insert("concurrency"); return;
            } else if (auto worker = std::dynamic_pointer_cast<LM::Frontend::AST::WorkerStatement>(s)) {
                impure = true; if (effects_out) effects_out->insert("concurrency"); return;
            } else if (auto staged = std::dynamic_pointer_cast<LM::Frontend::AST::StagedBlockStatement>(s)) {
                scan_stmt(staged->body);
            } else if (auto match = std::dynamic_pointer_cast<LM::Frontend::AST::MatchStatement>(s)) {
                scan_expr(match->value);
                for (auto& c : match->cases) { scan_expr(c.guard); scan_stmt(c.body); }
            } else if (auto cs = std::dynamic_pointer_cast<LM::Frontend::AST::ContractStatement>(s)) {
                scan_expr(cs->condition); scan_expr(cs->message);
            } else {
                // Unknown statement: be conservative.
                impure = true; if (effects_out) effects_out->insert("impure"); return;
            }
        };
        for (auto& s : f->body->statements) scan_stmt(s);
        return impure;
    };

    // Compute direct impurity and callee dependencies for each function.
    std::unordered_map<std::string, bool> direct_impure;
    std::unordered_map<std::string, std::set<std::string>> deps;
    std::unordered_map<std::string, std::set<std::string>> direct_effects;
    for (auto& [name, f] : funcs) {
        auto locals = collect_locals(f);
        std::set<std::string> effs;
        direct_impure[name] = body_impure(f, locals, &deps[name], &effs);
        direct_effects[name] = effs;
    }

    // Propagate: function pure iff not directly impure and all callees (functions in program) are pure.
    std::unordered_map<std::string, bool> pure;
    std::unordered_map<std::string, std::set<std::string>> func_effects;
    for (auto& [name, f] : funcs) {
        pure[name] = !direct_impure[name];
        func_effects[name] = direct_effects[name];
    }

    // Fixed-point: a function becomes impure if any callee is impure; union effects.
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& [name, f] : funcs) {
            if (!pure[name]) continue;
            for (const auto& dep : deps[name]) {
                auto it = funcs.find(dep);
                if (it != funcs.end()) {
                    if (!pure[dep]) { pure[name] = false; changed = true; break; }
                    // union callee effects
                    for (const auto& e : func_effects[dep]) {
                        if (func_effects[name].insert(e).second) changed = true;
                    }
                } else if (is_builtin(dep)) {
                    if (!is_builtin_pure(dep)) {
                        pure[name] = false; changed = true; break;
                    }
                    auto be = builtin_effects(dep);
                    for (const auto& e : be) if (func_effects[name].insert(e).second) changed = true;
                } else {
                    // unknown external -> conservatively impure
                    pure[name] = false; changed = true; break;
                }
            }
        }
    }

    // Intrinsic-backed stdlib stubs have trivial placeholder bodies; never
    // infer them pure, or they would be const-folded instead of dispatched.
    auto is_intrinsic_stub = [](const std::string& name) {
        auto& reg = LM::LIR::IntrinsicRegistry::getInstance();
        return reg.isIntrinsic(name) || reg.isIntrinsic("std.ffi." + name) ||
               reg.isIntrinsic("ffi." + name);
    };
    for (auto& [name, f] : funcs) {
        if (pure[name] && is_intrinsic_stub(name)) pure[name] = false;
        f->isPure = pure[name];
        if (!pure[name]) {
            if (func_effects[name].empty()) func_effects[name].insert("impure");
            f->effects.assign(func_effects[name].begin(), func_effects[name].end());
            f->capabilities = derive_capabilities(func_effects[name]);
        } else {
            f->effects.clear();
            f->capabilities.clear();
        }
    }

    // Infer purity for FrameDeclaration and MixinDeclaration methods.
    auto method_impure = [&](const std::shared_ptr<LM::Frontend::AST::FrameMethod>& m, std::set<std::string>* effects_out = nullptr) -> bool {
        if (!m || !m->body) return false;
        std::unordered_set<std::string> locals;
        for (const auto& p : m->parameters) locals.insert(p.first);
        for (const auto& op : m->optionalParams) locals.insert(op.first);
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Statement>&)> walk_locals =
            [&](const std::shared_ptr<LM::Frontend::AST::Statement>& s) {
                if (!s) return;
                if (auto v = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(s)) locals.insert(v->name);
                else if (auto b = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(s)) for (auto& x : b->statements) walk_locals(x);
                else if (auto i = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(s)) { walk_locals(i->thenBranch); if (i->elseBranch) walk_locals(i->elseBranch); }
                else if (auto w = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(s)) walk_locals(w->body);
                else if (auto f2 = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(s)) { if (f2->initializer) walk_locals(f2->initializer); walk_locals(f2->body); }
            };
        for (auto& s : m->body->statements) walk_locals(s);

        bool impure = false;
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Expression>&)> scan_expr =
            [&](const std::shared_ptr<LM::Frontend::AST::Expression>& e) {
                if (!e || impure) return;
                if (auto call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(e)) {
                    if (std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(call->callee)) { impure = true; if (effects_out) effects_out->insert("mutates"); return; }
                    if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(call->callee)) {
                        if (is_builtin(var->name) && !is_builtin_pure(var->name)) {
                            impure = true;
                            if (effects_out) {
                                if (var->name == "print" || var->name == "println" || var->name == "input") effects_out->insert("io");
                                else if (var->name == "read_file" || var->name == "write_file" || var->name == "open" || var->name == "close" || var->name == "flush") effects_out->insert("io");
                                else if (var->name == "spawn" || var->name == "send" || var->name == "recv" || var->name == "channel" || var->name == "sleep" || var->name == "yield") effects_out->insert("concurrency");
                                else if (var->name == "random" || var->name == "rand" || var->name == "time" || var->name == "now" || var->name == "clock") effects_out->insert("nondeterministic");
                                else effects_out->insert("impure");
                            }
                            return;
                        }
                    }
                    for (auto& a : call->arguments) scan_expr(a);
                } else if (auto bin = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(e)) {
                    scan_expr(bin->left); scan_expr(bin->right);
                } else if (auto un = std::dynamic_pointer_cast<LM::Frontend::AST::UnaryExpr>(e)) {
                    scan_expr(un->right);
                } else if (auto asg = std::dynamic_pointer_cast<LM::Frontend::AST::AssignExpr>(e)) {
                    if (!asg->name.empty()) {
                        if (locals.count(asg->name) == 0) { impure = true; if (effects_out) effects_out->insert("mutates"); return; }
                    } else { impure = true; if (effects_out) effects_out->insert("mutates"); return; }
                    if (asg->value) scan_expr(asg->value);
                }
            };
        std::function<void(const std::shared_ptr<LM::Frontend::AST::Statement>&)> scan_stmt =
            [&](const std::shared_ptr<LM::Frontend::AST::Statement>& s) {
                if (!s || impure) return;
                if (auto es = std::dynamic_pointer_cast<LM::Frontend::AST::ExprStatement>(s)) scan_expr(es->expression);
                else if (auto vd = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(s)) scan_expr(vd->initializer);
                else if (auto dd = std::dynamic_pointer_cast<LM::Frontend::AST::DestructuringDeclaration>(s)) scan_expr(dd->initializer);
                else if (auto b = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(s)) for (auto& x : b->statements) scan_stmt(x);
                else if (auto i = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(s)) { if (i->condition) scan_expr(i->condition); scan_stmt(i->thenBranch); if (i->elseBranch) scan_stmt(i->elseBranch); }
                else if (auto w = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(s)) { if (w->condition) scan_expr(w->condition); scan_stmt(w->body); }
                else if (auto f2 = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(s)) { if (f2->initializer) scan_stmt(f2->initializer); if (f2->condition) scan_expr(f2->condition); if (f2->increment) scan_expr(f2->increment); scan_stmt(f2->body); }
                else if (auto it = std::dynamic_pointer_cast<LM::Frontend::AST::IterStatement>(s)) { scan_expr(it->iterable); scan_stmt(it->body); }
                else if (auto r = std::dynamic_pointer_cast<LM::Frontend::AST::ReturnStatement>(s)) { if (r->value) scan_expr(r->value);             } else if (auto u = std::dynamic_pointer_cast<LM::Frontend::AST::UnsafeStatement>(s)) {
                if (effects_out) effects_out->insert("unsafe");
                scan_stmt(u->body);
            }
                else if (auto match = std::dynamic_pointer_cast<LM::Frontend::AST::MatchStatement>(s)) { scan_expr(match->value); for (auto& c : match->cases) { scan_expr(c.guard); scan_stmt(c.body); } }
                else if (auto cs = std::dynamic_pointer_cast<LM::Frontend::AST::ContractStatement>(s)) { scan_expr(cs->condition); scan_expr(cs->message); }
                else { impure = true; return; }
            };
        for (auto& s : m->body->statements) scan_stmt(s);
        return impure;
    };

    for (const auto& st : program->statements) {
        if (auto fr = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(st)) {
            for (auto& m : fr->methods) if (m) {
                std::set<std::string> effs;
                m->isPure = !method_impure(m, &effs);
                if (!m->isPure) {
                    if (effs.empty()) effs.insert("impure");
                    m->effects.assign(effs.begin(), effs.end());
                    m->capabilities = derive_capabilities(effs);
                } else { m->effects.clear(); m->capabilities.clear(); }
            }
        } else if (auto mx = std::dynamic_pointer_cast<LM::Frontend::AST::MixinDeclaration>(st)) {
            for (auto& m : mx->methods) if (m) {
                std::set<std::string> effs;
                m->isPure = !method_impure(m, &effs);
                if (!m->isPure) {
                    if (effs.empty()) effs.insert("impure");
                    m->effects.assign(effs.begin(), effs.end());
                    m->capabilities = derive_capabilities(effs);
                } else { m->effects.clear(); m->capabilities.clear(); }
            }
        }
    }

    if (std::getenv("LYMAR_DEBUG_PURITY")) {
        for (auto& [name, f] : funcs) {
            fprintf(stderr, "PURITY: %s = %s", name.c_str(), f->isPure ? "pure" : "impure");
            if (!f->effects.empty()) { fprintf(stderr, " effects=["); for (size_t i=0;i<f->effects.size();++i){ if(i) fprintf(stderr,","); fprintf(stderr,"%s",f->effects[i].c_str()); } fprintf(stderr,"]"); }
            if (!f->capabilities.empty()) { fprintf(stderr, " capabilities=["); for (size_t i=0;i<f->capabilities.size();++i){ if(i) fprintf(stderr,","); fprintf(stderr,"%s",f->capabilities[i].c_str()); } fprintf(stderr,"]"); }
            fprintf(stderr, "\n");
        }
        for (const auto& st : program->statements) {
            if (auto fr = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(st)) {
                for (auto& m : fr->methods) if (m) {
                    fprintf(stderr, "PURITY: %s.%s = %s", fr->name.c_str(), m->name.c_str(), m->isPure ? "pure" : "impure");
                    if (!m->effects.empty()) { fprintf(stderr, " effects=["); for (size_t i=0;i<m->effects.size();++i){ if(i) fprintf(stderr,","); fprintf(stderr,"%s",m->effects[i].c_str()); } fprintf(stderr,"]"); }
                    if (!m->capabilities.empty()) { fprintf(stderr, " capabilities=["); for (size_t i=0;i<m->capabilities.size();++i){ if(i) fprintf(stderr,","); fprintf(stderr,"%s",m->capabilities[i].c_str()); } fprintf(stderr,"]"); }
                    fprintf(stderr, "\n");
                }
            }
        }
    }
}

bool TypeChecker::is_function_pure(const std::string& name) {
    if (name.empty()) return true;
    auto it = function_signatures.find(name);
    if (it != function_signatures.end() && !it->second.declaration) {
        return is_builtin_pure(name);
    }
    // search current program
    if (current_program_) {
        for (const auto& st : current_program_->statements) {
            if (auto fd = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(st)) {
                if (fd->name == name) return fd->isPure;
            }
        }
    }
    // search modules
    for (const auto& [mpath, mod] : ModuleManager::getInstance().get_all_modules()) {
        if (!mod || !mod->ast) continue;
        for (const auto& st : mod->ast->statements) {
            if (auto fd = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(st)) {
                if (fd->name == name) return fd->isPure;
            }
        }
    }
    return false; // unknown -> conservatively impure
}

std::string TypeChecker::with_reason_help(const std::string& message,
                                          const std::string& reason,
                                          const std::string& help) {
    return message + "\n\n= reason: " + reason + "\n= help: " + help;
}

std::string TypeChecker::staged_arity_message(
    const std::string& subject,
    const std::vector<std::string>& param_names,
    size_t got, const std::string& call_name,
    const std::string& argument_kind) {
    const size_t want = param_names.size();
    std::string msg = subject + " expects " + std::to_string(want) + " " + argument_kind +
                      (want == 1 ? "" : "s") + ", got " + std::to_string(got);
    std::string names;
    for (size_t i = 0; i < param_names.size(); ++i) {
        if (i) names += ", ";
        names += param_names[i];
    }
    return with_reason_help(
        msg,
        "staged declarations are evaluated at compile time, so each call must match the declared parameter list",
        "call `" + call_name + "(" + names + ")`");
}

std::string TypeChecker::staged_arity_message(
    const std::string& subject,
    const std::vector<std::pair<std::string, std::shared_ptr<LM::Frontend::AST::TypeAnnotation>>>& params,
    size_t got, const std::string& call_name,
    const std::string& argument_kind) {
    std::vector<std::string> names;
    names.reserve(params.size());
    for (const auto& p : params) names.push_back(p.first);
    return staged_arity_message(subject, names, got, call_name, argument_kind);
}

std::string TypeChecker::staged_constant_message(const std::string& subject) {
    return with_reason_help(
        subject,
        "staged code runs at compile time, so this value must be known before the program runs",
        "use a literal, a `const` binding, or an expression made only of compile-time constants");
}

void TypeChecker::add_error(const std::string& message, int line, const std::string& lexeme_hint,
                          const std::vector<LM::Error::Edit>& edits) {
    if (suppress_errors_ > 0) return;
    std::string normalized_message = message;
    if (normalized_message.find("\n\n= reason:") == std::string::npos) {
        std::string reason;
        std::string help;
        if (normalized_message.rfind("staged evaluation error:", 0) == 0) {
            reason = "staged code runs at compile time, so this operation must stay finite and compile-time safe";
            help = "use only compile-time-safe values and constructs in staged code";
            if (normalized_message.find("maximum recursion depth") != std::string::npos) {
                reason = "staged evaluation is bounded to prevent infinite compile-time recursion";
                help = "reduce recursion depth or rewrite the staged function without unbounded recursion";
            } else if (normalized_message.find("instruction limit") != std::string::npos) {
                reason = "staged evaluation is bounded to keep compile times finite";
                help = "reduce compile-time work in the staged code";
            } else if (normalized_message.find("allocation limit") != std::string::npos) {
                reason = "staged evaluation is bounded to keep compile-time memory finite";
                help = "reduce compile-time allocations in the staged code";
            } else if (normalized_message.find("cannot call") != std::string::npos) {
                reason = "stage 0 has no host access";
                help = "use a staged-compatible operation or compute the value at runtime";
            }
        } else if (normalized_message.rfind("stage 0 VM:", 0) == 0) {
            reason = "stage 0 evaluates staged code at compile time without host access";
            help = "rewrite the staged code to use only compile-time-safe operations";
            if (normalized_message.find("has no body") != std::string::npos) {
                reason = "a staged function must have a body to evaluate at compile time";
                help = "add a body to the staged function";
            } else if (normalized_message.find("is not available") != std::string::npos) {
                reason = "the operation is not available during stage-0 evaluation";
                help = "rewrite the staged code to avoid the unavailable operation";
            } else if (normalized_message.find("cannot call") != std::string::npos) {
                reason = "stage 0 cannot call the requested function at compile time";
                help = "use a staged-compatible function or compute the value at runtime";
            }
        } else if (normalized_message.find("could not be evaluated at compile time") != std::string::npos) {
            reason = "staged code must evaluate at compile time";
            help = "rewrite it using only compile-time-safe constructs";
        } else if (normalized_message.find("Ownership error") != std::string::npos) {
            reason = "ownership is verified at compile time to prevent use-after-move and related errors";
            help = "do not use or reassign moved bindings; clone or borrow instead";
        }
        if (!reason.empty()) {
            normalized_message += "\n\n= reason: " + reason + "\n= help: " + help;
        }
    }
    errors.push_back(normalized_message);

    int column = 1;
    std::string lexeme = lexeme_hint;
    std::string context = "";

    // Auto-extract context, column, and lexeme if current_source and line are available
    if (line > 0 && !current_source.empty()) {
        std::vector<std::string> lines = Debugger::splitLines(current_source);
        if (line <= int(lines.size())) {
            std::string line_text = lines[line - 1];
            context = line_text;

            if (lexeme.empty()) {
                // Try to find a sensible column and lexeme based on the error message
                // E.g., if error contains "Cannot find variable `foo`" or "variable 'foo'"
                size_t start_quote = message.find('`');
                size_t end_quote = std::string::npos;
                if (start_quote != std::string::npos) {
                    end_quote = message.find('`', start_quote + 1);
                }
                if (start_quote == std::string::npos) {
                    start_quote = message.find('\'');
                    if (start_quote != std::string::npos) {
                        end_quote = message.find('\'', start_quote + 1);
                    }
                }

                if (start_quote != std::string::npos && end_quote != std::string::npos) {
                    lexeme = message.substr(start_quote + 1, end_quote - start_quote - 1);
                }
            }

            if (!lexeme.empty()) {
                size_t pos = line_text.find(lexeme);
                if (pos != std::string::npos) {
                    column = static_cast<int>(pos) + 1;
                }
            } else {
                // Find first non-whitespace character as fallback
                size_t first_non_ws = line_text.find_first_not_of(" \t");
                if (first_non_ws != std::string::npos) {
                    column = static_cast<int>(first_non_ws) + 1;
                }
            }
        }
    }
    
    if (line > 0 && !current_source.empty()) {
        Debugger::error(normalized_message, line, column, InterpretationStage::SEMANTIC, current_source, current_file_path, lexeme, "");
    } else {
        Debugger::error(normalized_message, line, column, InterpretationStage::SEMANTIC, "(in REPL)", "(in REPL)", lexeme, "");
    }

    LM::Error::Message _tcmsg(
        LM::Error::ErrorCatalog::getInstance().codeFor(normalized_message, InterpretationStage::SEMANTIC),
        "Semantic Error", normalized_message, current_file_path, line, column, lexeme, InterpretationStage::SEMANTIC);
    int _tcspan = lexeme.empty() ? 1 : static_cast<int>(lexeme.size());
    _tcmsg.spanLength = _tcspan;
    _tcmsg.endColumn = (column > 0 ? column + _tcspan : 0);
    _tcmsg.edits = edits;
    error_messages.push_back(_tcmsg);
}

void TypeChecker::add_error(const std::string& message, int line, int column, const std::string& context, 
                         const std::string& lexeme, const std::string& expected_value,
                         const std::vector<LM::Error::Edit>& edits) {
    if (suppress_errors_ > 0) return;
    // Enhanced error with lexeme and expected value information
    std::string enhancedMessage = message;
    if (!lexeme.empty()) {
        enhancedMessage += " (at '" + lexeme + "')";
    }
    if (!expected_value.empty()) {
        enhancedMessage += " - expected: " + expected_value;
    }
    
    errors.push_back(enhancedMessage);
    if (line > 0 && !current_source.empty()) {
        Debugger::error(enhancedMessage, line, column, InterpretationStage::SEMANTIC, current_source, current_file_path, lexeme, "");
    } else {
        Debugger::error(enhancedMessage, line, column, InterpretationStage::SEMANTIC, "repl", "repl", lexeme, "");
    }

    LM::Error::Message _tcmsg2(
        LM::Error::ErrorCatalog::getInstance().codeFor(enhancedMessage, InterpretationStage::SEMANTIC),
        "Semantic Error", enhancedMessage, current_file_path, line, column, lexeme, InterpretationStage::SEMANTIC);
    int _tcspan2 = lexeme.empty() ? 1 : static_cast<int>(lexeme.size());
    _tcmsg2.spanLength = _tcspan2;
    _tcmsg2.endColumn = (column > 0 ? column + _tcspan2 : 0);
    _tcmsg2.edits = edits;
    error_messages.push_back(_tcmsg2);
}

void TypeChecker::add_type_error(const std::string& expected, const std::string& found, int line,
                                const std::vector<LM::Error::Edit>& edits) {
    // Generate more specific type error messages
    std::string enhancedMessage = "type mismatch\n\n= expected: `" + expected + "`\n= found: `" + found + "`";
    
    // Add specific reasons for common type mismatches
    if (found == "Any" || found == "any") {
        enhancedMessage += "\n\n= reason: the value has type `any`, which cannot be used where a specific type is required";
        enhancedMessage += "\n= help: provide a value of type `" + expected + "` or add explicit type annotation";
    } else if (expected.find("List") != std::string::npos && found.find("List") != std::string::npos) {
        enhancedMessage += "\n\n= reason: list element types do not match";
        enhancedMessage += "\n= help: ensure all list elements have the same type";
    } else if (expected.find("Dict") != std::string::npos && found.find("Dict") != std::string::npos) {
        enhancedMessage += "\n\n= reason: dictionary key or value types do not match";
        enhancedMessage += "\n= help: ensure dictionary keys and values have consistent types";
    } else if (expected == "String" || expected == "str") {
        enhancedMessage += "\n\n= reason: a string value is required here";
        enhancedMessage += "\n= help: provide a string literal or convert the value to a string";
    } else if (expected == "Int" || expected == "int" || expected.find("int") != std::string::npos) {
        enhancedMessage += "\n\n= reason: an integer value is required here";
        enhancedMessage += "\n= help: provide an integer literal or convert the value to an integer";
    } else if (expected == "Bool" || expected == "bool") {
        enhancedMessage += "\n\n= reason: a boolean value is required here";
        enhancedMessage += "\n= help: provide a boolean literal (true or false) or a boolean expression";
    }
    
    add_error(enhancedMessage, line, "", edits);
}

// =============================================================================
// SCOPE MANAGEMENT (declare_variable/lookup_variable/enter_scope/exit_scope)
// Memory-safety helpers, get_code_context, check_assert_call, is_visible and
// related utilities live in their canonical TUs (memory.cpp / utils.cpp).
// =============================================================================

void TypeChecker::enter_scope() {
    current_scope = std::make_unique<Scope>(std::move(current_scope), current_function);
    type_system.pushScope();
}

void TypeChecker::exit_scope() {
    if (current_scope && current_scope->parent) {
        current_scope = std::move(current_scope->parent);
    }
    type_system.popScope();
}

void TypeChecker::declare_variable(const std::string& name, TypePtr type, bool immutable) {
    if (current_scope) {
        current_scope->declare(name, type, immutable);
    }
}

TypePtr TypeChecker::lookup_variable(const std::string& name) {
    TypePtr res = current_scope ? current_scope->lookup(name) : nullptr;
    if (!res) {
        auto it = variable_types.find(name);
        if (it != variable_types.end()) res = it->second;
    }
    return res;
}

} // namespace Frontend
} // namespace LM
