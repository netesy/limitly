    attempt_ai_repair = [=]() mutable -> int {
        if (!ai_repair) return 0;
        std::string cmd = ai_command;
        if (cmd.empty()) {
            const char* env = std::getenv("LYMAR_AI_REPAIR_CMD");
            if (env) cmd = env;
        }
        if (cmd.empty()) {
            std::cerr << "[ai-repair] no command configured; set --ai-command or LYMAR_AI_REPAIR_CMD\n";
            return 1;
        }
        if (ai_budget <= 0.0) {
            std::cerr << "[ai-repair] requires --ai-budget > 0 for cost control\n";
            return 1;
        }
        if (ai_privacy != "none" && ai_privacy != "diagnostics" && ai_privacy != "snippets" && ai_privacy != "full") {
            std::cerr << "[ai-repair] invalid --ai-privacy value\n";
            return 1;
        }

        std::vector<LintDiagnostic> lint_diags;
        for (const auto& file : files_to_fix) {
            auto ds = lintFile(file, lint_opts);
            for (const auto& d : ds) lint_diags.push_back(d);
        }
        std::vector<LM::Error::Message> compiler_msgs = LM::Compiler::getLastDiagnostics();

        std::set<std::string> relevant_files;
        for (const auto& d : lint_diags) if (!d.file.empty()) relevant_files.insert(d.file);
        for (const auto& m : compiler_msgs) {
            std::string f = m.filePath.empty() ? entry_file : m.filePath;
            if (!f.empty()) relevant_files.insert(f);
        }
        if (relevant_files.empty() && !entry_file.empty()) relevant_files.insert(entry_file);

        LM::DAP::DapJson::Value req = LM::DAP::DapJson::Value::object();
        req["version"] = 1;
        req["task"] = std::string("repair");
        req["privacy"] = ai_privacy;
        req["entry"] = entry_file;
        req["budget_usd"] = ai_budget;
        req["max_tokens"] = static_cast<int64_t>(ai_max_tokens);

        LM::DAP::DapJson::Value files_arr = LM::DAP::DapJson::Value::array();
        for (const auto& file : relevant_files) {
            std::ifstream in(file);
            if (!in.is_open()) continue;
            std::ostringstream ss; ss << in.rdbuf();
            std::string content = ss.str();

            LM::DAP::DapJson::Value fobj = LM::DAP::DapJson::Value::object();
            fobj["path"] = file;

            LM::DAP::DapJson::Value darr = LM::DAP::DapJson::Value::array();
            for (const auto& d : lint_diags) {
                if (d.file != file) continue;
                LM::DAP::DapJson::Value dobj = LM::DAP::DapJson::Value::object();
                dobj["severity"] = d.severity;
                dobj["rule"] = d.rule;
                dobj["line"] = static_cast<int64_t>(d.line);
                dobj["column"] = static_cast<int64_t>(d.column);
                dobj["message"] = d.message;
                dobj["help"] = d.help;
                darr.arr_val.push_back(dobj);
            }
            for (const auto& m : compiler_msgs) {
                std::string mf = m.filePath.empty() ? entry_file : m.filePath;
                if (mf != file) continue;
                LM::DAP::DapJson::Value dobj = LM::DAP::DapJson::Value::object();
                dobj["severity"] = std::string("error");
                dobj["rule"] = m.errorCode;
                dobj["line"] = static_cast<int64_t>(m.line > 0 ? m.line : 1);
                dobj["column"] = static_cast<int64_t>(m.column > 0 ? m.column : 1);
                dobj["message"] = m.description;
                dobj["help"] = m.suggestion.empty() ? m.hint : m.suggestion;
                darr.arr_val.push_back(dobj);
            }
            fobj["diagnostics"] = darr;

            if (ai_privacy != "none" && ai_privacy != "diagnostics") {
                if (ai_privacy == "full") {
                    fobj["content"] = content;
                } else {
                    std::set<int> lines_needed;
                    for (const auto& d : lint_diags) {
                        if (d.file != file) continue;
                        for (int ll = (int)d.line - 2; ll <= (int)d.line + 2; ++ll) if (ll >= 1) lines_needed.insert(ll);
                    }
                    for (const auto& m : compiler_msgs) {
                        std::string mf = m.filePath.empty() ? entry_file : m.filePath;
                        if (mf != file) continue;
                        int ln = m.line > 0 ? m.line : 1;
                        for (int ll = ln - 2; ll <= ln + 2; ++ll) if (ll >= 1) lines_needed.insert(ll);
                    }
                    std::ostringstream snip;
                    std::istringstream cstream(content);
                    std::string cline;
                    int cur = 1;
                    while (std::getline(cstream, cline)) {
                        if (lines_needed.count(cur)) {
                            snip << cur << ": " << cline << "\n";
                        }
                        ++cur;
                    }
                    fobj["content"] = snip.str();
                }
            }
            files_arr.arr_val.push_back(fobj);
        }
        req["files"] = files_arr;

        std::string request_json = req.serialize();
        double est_tokens = (double)request_json.size() / 4.0;
        double est_cost = (est_tokens / 1000.0) * ai_cost_per_1k;
        if (est_cost > ai_budget) {
            std::cerr << "[ai-repair] estimated cost " << est_cost << " exceeds budget " << ai_budget << "\n";
            return 1;
        }

        fs::path tmpdir = fs::temp_directory_path();
        fs::path req_path = tmpdir / "lymar_ai_request.json";
        fs::path resp_path = tmpdir / "lymar_ai_response.json";
        {
            std::ofstream out(req_path);
            if (!out.is_open()) { std::cerr << "[ai-repair] cannot write request\n"; return 1; }
            out << request_json;
        }
        fs::remove(resp_path);

        std::string shell_cmd = cmd + " < \"" + req_path.string() + "\" > \"" + resp_path.string() + "\"";
        int rc = std::system(shell_cmd.c_str());
        if (rc != 0) {
            std::cerr << "[ai-repair] command failed with code " << rc << "\n";
            return 1;
        }
        std::ifstream resp_in(resp_path);
        if (!resp_in.is_open()) {
            std::cerr << "[ai-repair] no response file\n";
            return 1;
        }
        std::ostringstream resp_ss; resp_ss << resp_in.rdbuf();
        std::string resp_json = resp_ss.str();
        if (resp_json.empty()) {
            std::cerr << "[ai-repair] empty response\n";
            return 1;
        }

        LM::DAP::DapJson::Parser parser(resp_json);
        LM::DAP::DapJson::Value resp = parser.parse();
        if (resp.has("error")) {
            std::cerr << "[ai-repair] provider error: " << resp["error"].as_string() << "\n";
            return 1;
        }
        if (resp.has("cost_usd")) {
            double cost = resp["cost_usd"].as_double();
            if (cost > ai_budget) {
                std::cerr << "[ai-repair] provider cost " << cost << " exceeds budget " << ai_budget << "\n";
                return 1;
            }
        }

        std::vector<LM::Error::Edit> ai_edits;
        if (resp.has("edits") && resp["edits"].is_array()) {
            for (size_t i = 0; i < resp["edits"].size() && ai_edits.size() < ai_max_edits; ++i) {
                const auto& e = resp["edits"][i];
                if (!e.is_object()) continue;
                LM::Error::Edit edit;
                edit.file = e.has("file") ? e["file"].as_string() : std::string();
                edit.startLine = (int)e["startLine"].as_int();
                edit.startColumn = (int)e["startColumn"].as_int();
                edit.endLine = (int)e["endLine"].as_int();
                edit.endColumn = (int)e["endColumn"].as_int();
                edit.replacement = e.has("replacement") ? e["replacement"].as_string() : std::string();
                if (edit.file.empty()) edit.file = entry_file;
                if (edit.startLine <= 0) edit.startLine = 1;
                if (edit.startColumn <= 0) edit.startColumn = 1;
                if (edit.endLine <= 0) edit.endLine = edit.startLine;
                if (edit.endColumn <= 0) edit.endColumn = edit.startColumn;
                ai_edits.push_back(edit);
            }
        } else {
            std::cerr << "[ai-repair] response must contain 'edits' array\n";
            return 1;
        }

        if (ai_edits.empty()) {
            std::cout << "[ai-repair] no edits returned\n";
            return 0;
        }

        std::vector<LM::Error::Edit> filtered;
        for (const auto& e : ai_edits) {
            if (relevant_files.count(e.file)) filtered.push_back(e);
        }
        ai_edits = filtered;
        if (ai_edits.empty()) {
            std::cout << "[ai-repair] no applicable edits\n";
            return 0;
        }

        if (ai_dry_run || !ai_apply) {
            std::cout << "[ai-repair] " << ai_edits.size() << " proposed edit(s) (dry run)\n";
            for (const auto& e : ai_edits) {
                std::cout << "  " << e.file << ":" << e.startLine << ":" << e.startColumn
                          << " -> " << e.replacement << "\n";
            }
            return 0;
        }

        std::set<std::string> touched;
        for (const auto& e : ai_edits) touched.insert(e.file);
        if (ai_backup) {
            for (const auto& f : touched) {
                std::error_code ec;
                fs::copy_file(f, f + ".ai-backup", fs::copy_options::overwrite_existing, ec);
            }
        }
        auto restore = [&]() {
            if (!ai_backup) return;
            for (const auto& f : touched) {
                std::error_code ec;
                if (fs::exists(f + ".ai-backup")) fs::copy_file(f + ".ai-backup", f, fs::copy_options::overwrite_existing, ec);
            }
        };
        auto cleanup = [&]() {
            if (!ai_backup) return;
            for (const auto& f : touched) {
                std::error_code ec;
                fs::remove(f + ".ai-backup", ec);
            }
        };

        size_t total_applied = 0;
        for (const auto& file : touched) {
            std::ifstream in(file);
            if (!in.is_open()) continue;
            std::vector<std::string> lines;
            std::string l;
            while (std::getline(in, l)) lines.push_back(l);
            in.close();
            bool trailing_newline = false;
            {
                std::ifstream probe(file, std::ios::binary | std::ios::ate);
                if (probe.is_open()) {
                    std::streamoff sz = probe.tellg();
                    if (sz > 0) {
                        probe.seekg(-1, std::ios::end);
                        char last = 0;
                        if (probe.get(last) && last == (char)10) trailing_newline = true;
                    }
                }
            }
            std::vector<LM::Error::Edit> file_edits;
            for (const auto& e : ai_edits) if (e.file == file) file_edits.push_back(e);
            auto original_copy = lines;
            std::string edit_error;
            int fixes = Linter::applyEdits(lines, file_edits, &edit_error);
            if (fixes < 0) {
                std::cerr << "[ai-repair] apply failed: " << edit_error << "\n";
                restore();
                return 1;
            }
            if (fixes <= 0) continue;
            std::vector<std::string> final_lines;
            for (const auto& line_str : lines) {
                if (line_str == "__LYMAR_REMOVED_LINE__") continue;
                final_lines.push_back(line_str);
            }
            std::string new_content;
            for (size_t li = 0; li < final_lines.size(); ++li) {
                new_content += final_lines[li];
                if (li + 1 < final_lines.size() || trailing_newline) new_content += (char)10;
            }
            std::ofstream out(file);
            if (!out.is_open()) { restore(); return 1; }
            out << new_content;
            out.close();
            total_applied += (size_t)fixes;
            std::cout << green << "Applied " << fixes << " AI edit(s) in " << file << reset << std::endl;
        }

        if (total_applied == 0) {
            std::cout << "[ai-repair] no edits applied\n";
            cleanup();
            return 0;
        }

        if (ai_verify) {
            size_t rem_err = 0, rem_warn = 0;
            for (const auto& file : files_to_fix) {
                auto ds = lintFile(file, lint_opts);
                for (const auto& d : ds) {
                    if (d.severity == "error") ++rem_err; else ++rem_warn;
                }
            }
            if (rem_err > 0) {
                std::cerr << "[ai-repair] verification failed: lint errors remain\n";
                restore();
                return 1;
            }
            int _build_rc = LM::Compiler::executeFile(entry_file, options);
            if (_build_rc != 0) {
                std::cerr << "[ai-repair] verification failed: build errors remain\n";
                restore();
                return 1;
            }
            if (!no_run) {
                LM::CompileOptions run_options;
                run_options.include_dirs = brute_include_dirs;
                run_options.native_sources = brute_native_sources;
                run_options.native_include_dirs = brute_native_include_dirs;
                run_options.native_cflags = brute_native_cflags;
                run_options.native_link_libs = brute_native_link_libs;
                run_options.bind_headers = brute_bind_headers;
                run_options.bind_lib_paths = brute_bind_lib_paths;
                run_options.bind_namespaces = brute_bind_namespaces;
                int rrc = LM::Compiler::executeFile(entry_file, run_options);
                if (rrc != 0) {
                    std::cerr << "[ai-repair] verification failed: run failed\n";
                    restore();
                    return 1;
                }
            }
        }

        cleanup();
        std::cout << "[ai-repair] completed successfully\n";
        return 0;
    };

