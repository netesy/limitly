(function () {
  function getCsrfToken() {
    var meta = document.querySelector('meta[name="csrf-token"]');
    return meta ? meta.getAttribute("content") || "" : "";
  }

  function morphChildren(oldEl, newEl) {
    // Sync attributes
    var i;
    for (i = oldEl.attributes.length - 1; i >= 0; i--) {
      var attr = oldEl.attributes[i].name;
      if (!newEl.hasAttribute(attr)) oldEl.removeAttribute(attr);
    }
    for (i = 0; i < newEl.attributes.length; i++) {
      var na = newEl.attributes[i];
      if (oldEl.getAttribute(na.name) !== na.value) {
        oldEl.setAttribute(na.name, na.value);
      }
    }
    if (oldEl.tagName === "INPUT" || oldEl.tagName === "TEXTAREA" || oldEl.tagName === "SELECT") {
      if (oldEl.tagName === "INPUT" && oldEl.type === "checkbox") {
        if (oldEl.checked !== newEl.checked) oldEl.checked = newEl.checked;
        return;
      }
      if (document.activeElement !== oldEl && oldEl.value !== newEl.value) {
        oldEl.value = newEl.value;
      }
      return;
    }
    var oldKids = Array.from(oldEl.childNodes);
    var newKids = Array.from(newEl.childNodes);
    var maxLen = Math.max(oldKids.length, newKids.length);
    for (i = 0; i < maxLen; i++) {
      var ok = oldKids[i];
      var nk = newKids[i];
      if (!ok && nk) {
        oldEl.appendChild(nk.cloneNode(true));
      } else if (ok && !nk) {
        oldEl.removeChild(ok);
      } else if (ok.nodeType !== nk.nodeType || ok.nodeName !== nk.nodeName) {
        oldEl.replaceChild(nk.cloneNode(true), ok);
      } else if (ok.nodeType === Node.TEXT_NODE) {
        if (ok.textContent !== nk.textContent) ok.textContent = nk.textContent;
      } else if (ok.nodeType === Node.ELEMENT_NODE) {
        morphChildren(ok, nk);
      }
    }
  }

  async function lycanSend(root, method, param, updates, params, target) {
    var raw = root.getAttribute("lycan:snapshot");
    if (!raw) return;
    var snap = JSON.parse(raw);
    var headers = {
      "Content-Type": "application/json",
      "Accept": "application/json"
    };
    var csrf = getCsrfToken();
    if (csrf) headers["X-CSRF-Token"] = csrf;
    var payload = {
      snapshot: snap,
      method: method || "",
      param: param || "",
      updates: updates || {}
    };
    if (target) payload.target = target;
    if (params && params.length) payload.params = params;

    var res = await fetch("/lycan/update", {
      method: "POST",
      headers: headers,
      body: JSON.stringify(payload)
    });
    if (!res.ok) return;
    var data = await res.json();
    if (data && data.snapshot) {
      root.setAttribute("lycan:snapshot", JSON.stringify(data.snapshot));
    }
    if (data && data.html) {
      if (data.target) {
        // Swap only the targeted island/region instead of morphing the whole component.
        var island = root.querySelector('[lycan\\:island="' + data.target + '"],[data-lycan-island="' + data.target + '"]');
        if (island) { island.innerHTML = data.html; initRichEditors(island); }
      } else {
        var tmp = document.createElement("div");
        tmp.innerHTML = data.html;
        var nextRoot = tmp.firstElementChild;
        if (nextRoot) {
          morphChildren(root, nextRoot);
          initRichEditors(root);
        }
      }
    }
    if (data && Array.isArray(data.dispatches)) {
      data.dispatches.forEach(function (ev) {
        var evName = typeof ev === "string" ? ev : (ev && ev.name);
        if (!evName) return;
        var detail = (typeof ev === "object" && ev.params) ? ev.params : null;
        window.dispatchEvent(new CustomEvent(evName, { detail: detail }));
      });
    }
    if (data && data.errors && typeof data.errors === "object") {
      root.setAttribute("data-lycan-errors", JSON.stringify(data.errors));
      window.dispatchEvent(new CustomEvent("lycan:errors", { detail: data.errors }));
    }
    if (data && typeof data.url_query === "string" && data.url_query.length > 0) {
      var u = new URL(window.location.href);
      u.searchParams.set("q", data.url_query);
      window.history.replaceState({}, "", u.toString());
    }
    return data;
  }

  function setBusy(root, busy) {
    if (!root) return;
    root.classList.toggle("lycan-loading", !!busy);
    root.querySelectorAll("[lycan\\:click], [lycan\\:submit]").forEach(function (el) {
      if (busy) {
        if (el.dataset.lycanWasDisabled !== "1") {
          el.dataset.lycanWasDisabled = el.disabled ? "1" : "0";
          el.disabled = true;
        }
      } else if (el.dataset.lycanWasDisabled !== undefined) {
        el.disabled = el.dataset.lycanWasDisabled === "1";
        delete el.dataset.lycanWasDisabled;
      }
    });
  }

  async function lycanStateless(root, method, param, params, target) {
    if (!root || root.classList.contains("lycan-loading")) return;
    var raw = root.getAttribute("lycan:snapshot");
    var name = "";
    if (raw) { try { name = JSON.parse(raw).name || ""; } catch (e) {} }
    if (!name) return;
    setBusy(root, true);
    try {
      var headers = { "Content-Type": "application/json", "Accept": "application/json" };
      var csrf = getCsrfToken();
      if (csrf) headers["X-CSRF-Token"] = csrf;
      var payload = { name: name, method: method || "", param: param || "" };
      if (params && params.length) payload.params = params;
      if (target) payload.target = target;
      var res = await fetch("/lycan/stateless", { method: "POST", headers: headers, body: JSON.stringify(payload) });
      if (!res.ok) return;
      var data = await res.json();
      if (data && data.html) {
        if (data.target) {
          var island = root.querySelector('[lycan\\:island="' + data.target + '"],[data-lycan-island="' + data.target + '"]');
          if (island) { island.innerHTML = data.html; initRichEditors(island); }
        } else {
          // Replace the component's inner content (no snapshot wrapper).
          root.innerHTML = data.html;
          initRichEditors(root);
        }
      }
      if (data && Array.isArray(data.dispatches)) {
        data.dispatches.forEach(function (ev) {
          var evName = typeof ev === "string" ? ev : (ev && ev.name);
          if (!evName) return;
          var detail = (typeof ev === "object" && ev.params) ? ev.params : null;
          window.dispatchEvent(new CustomEvent(evName, { detail: detail }));
        });
      }
      if (data && typeof data.redirect === "string" && data.redirect.length > 0) {
        window.location.href = data.redirect;
      }
      if (data && data.errors && typeof data.errors === "object") {
        window.dispatchEvent(new CustomEvent("lycan:errors", { detail: data.errors }));
      }
      return data;
    } finally {
      setBusy(root, false);
    }
  }

  async function lycanRun(root, method, param, updates, params, target) {
    if (!root || root.classList.contains("lycan-loading")) return;
    setBusy(root, true);
    try {
      var data = await lycanSend(root, method, param, updates, params, target);
      if (data && typeof data.redirect === "string" && data.redirect.length > 0) {
        window.location.href = data.redirect;
      }
    } finally {
      setBusy(root, false);
    }
  }

  // File uploads: <input type="file" lycan:upload="prop">
  // Uploads to /lycan/upload, then syncs the returned storage path into state.
  document.addEventListener("change", function (e) {
    var el = e.target.closest("[lycan\\:upload]");
    if (!el || !el.files || el.files.length === 0) return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var prop = el.getAttribute("lycan:upload") || "";
    var file = el.files[0];
    var reader = new FileReader();
    reader.onload = function () {
      // Binary transport: send base64 content so bytes survive the JSON hop.
      var content = String(reader.result || "");
      var headers = { "Content-Type": "application/json" };
      var csrf = getCsrfToken();
      if (csrf) headers["X-CSRF-Token"] = csrf;
      fetch("/lycan/upload", {
        method: "POST",
        headers: headers,
        body: JSON.stringify({ filename: file.name, content_base64: content, encoding: "base64" })
      }).then(function (r) { return r.json().then(function (body) { return { ok: r.ok, body: body }; }); }).then(function (up) {
        if (!up || !up.ok || !up.body || !up.body.path) {
          var msg = (up && up.body && up.body.error) ? up.body.error : "Upload failed";
          window.dispatchEvent(new CustomEvent("lycan:upload-error", { detail: { prop: prop, error: msg } }));
          return;
        }
        var u = collectModels(root);
        u[prop] = up.body.path;
        lycanRun(root, "__sync", prop, u);
      }).catch(function () {});
    };
    reader.readAsDataURL(file);
  });

  // Supported model binding modifiers: plain, .live, .lazy, .blur, .change,
  // .defer (deferred to the next action/submit).
  var MODEL_ATTRS = ["lycan:model", "lycan:model.live", "lycan:model.lazy", "lycan:model.blur", "lycan:model.change", "lycan:model.defer"];
  function modelKey(el) {
    for (var i = 0; i < MODEL_ATTRS.length; i++) {
      var v = el.getAttribute(MODEL_ATTRS[i]);
      if (v !== null && v !== "") return v;
    }
    return "";
  }
  function collectModels(root) {
    // Flush CodeMirror editors into their backing textareas first so the
    // AJAX path round-trips the same value as a native submit.
    document.querySelectorAll("textarea.lyv-code-input").forEach(function (ta) {
      if (ta.__cm && typeof ta.__cm.getValue === "function") {
        ta.value = ta.__cm.getValue();
        if (typeof ta.__cm.save === "function") ta.__cm.save();
      }
    });
    var u = {};
    var groups = {};
    root.querySelectorAll("[lycan\\:model],[lycan\\:model\\.live],[lycan\\:model\\.lazy],[lycan\\:model\\.blur],[lycan\\:model\\.change],[lycan\\:model\\.defer]").forEach(function (el) {
      var k = modelKey(el);
      if (!k) return;
      if (el.type === "checkbox") {
        if (!groups[k]) groups[k] = [];
        if (el.checked) groups[k].push(el.value || "1");
        return;
      }
      u[k] = el.value;
    });
    Object.keys(groups).forEach(function (k) {
      u[k] = groups[k].length ? "," + groups[k].join(",") + "," : "";
    });
    return u;
  }

  document.addEventListener("click", function (e) {
    var btn = e.target.closest("[lycan\\:click]");
    if (!btn) return;
    var root = btn.closest("[lycan\\:id]");
    if (!root) return;
    e.preventDefault();
    var expr = btn.getAttribute("lycan:click") || "";
    var cfm = btn.getAttribute("lycan:confirm");
    if (cfm && !window.confirm(cfm)) return;
    var act = parseAction(expr);
    var modal = btn.getAttribute("lycan:modal");
    var target = btn.getAttribute("lycan:target") || "";
    var stateless = btn.hasAttribute("lycan:stateless");
    if (modal) {
      openModal(root, btn, act, modal);
      return;
    }
    if (stateless) {
      lycanStateless(root, act.method, act.param, act.params, target);
      return;
    }
    lycanRun(root, act.method, act.param, collectModels(root), act.params, target);
  });

  // Parse action expressions with typed parameters. Examples:
  //   save               -> no params
  //   delete('42')       -> param "42"
  //   resize(10, true)   -> params [10, true]
  //   submit({id: '1'})  -> JSON-ish literal kept as JSON text
  function splitArgs(raw) {
    var out = [];
    var cur = "";
    var depth = 0;
    var quote = "";
    for (var i = 0; i < raw.length; i++) {
      var ch = raw[i];
      if (quote) {
        cur += ch;
        if (ch === quote && raw[i - 1] !== "\\") quote = "";
      } else if (ch === "\"" || ch === "'") {
        quote = ch; cur += ch;
      } else if (ch === "(" || ch === "[" || ch === "{") {
        depth++; cur += ch;
      } else if (ch === ")" || ch === "]" || ch === "}") {
        depth--; cur += ch;
      } else if (ch === "," && depth === 0) {
        if (cur.trim()) out.push(cur.trim());
        cur = "";
      } else {
        cur += ch;
      }
    }
    if (cur.trim()) out.push(cur.trim());
    return out;
  }

  function parseTypedArg(tok) {
    if (tok.length >= 2 && ((tok[0] === "'" && tok[tok.length - 1] === "'") || (tok[0] === '"' && tok[tok.length - 1] === '"'))) {
      return tok.slice(1, -1);
    }
    if (/^-?\d+(\.\d+)?$/.test(tok)) return Number(tok);
    if (tok === "true") return true;
    if (tok === "false") return false;
    if (tok === "null") return null;
    if (tok[0] === "{" || tok[0] === "[") {
      // Accept JSON, or a simple JS object literal with single-quoted values/keys.
      try { return JSON.parse(tok); } catch (e) {}
      try { return (new Function("return (" + tok + ")"))(); } catch (e2) { return tok; }
    }
    return tok;
  }

  function parseAction(expr) {
    var m = expr || "";
    var idx = m.indexOf("(");
    if (idx <= 0) return { method: m.trim(), param: "", params: [] };
    var method = m.slice(0, idx).trim();
    var inner = m.slice(idx + 1, m.lastIndexOf(")"));
    var args = splitArgs(inner).map(parseTypedArg);
    var param = "";
    if (args.length === 1) {
      param = typeof args[0] === "string" ? args[0] : JSON.stringify(args[0]);
    } else if (args.length > 1) {
      param = JSON.stringify(args);
    }
    return { method: method, param: param, params: args };
  }

  // Action modal: lycan:modal="Title" opens a dialog with the button's
  // action as the confirm callback (modal-driven actions, Livewire parity).
  function openModal(root, trigger, act, title) {
    var prev = document.getElementById("lycan-modal-overlay");
    if (prev && prev.parentNode) prev.parentNode.removeChild(prev);
    var overlay = document.createElement("div");
    overlay.id = "lycan-modal-overlay";
    overlay.className = "lycan-modal-overlay";
    var card = document.createElement("div");
    card.className = "lycan-modal";
    card.setAttribute("role", "dialog");
    card.setAttribute("aria-modal", "true");
    var heading = document.createElement("h3");
    heading.className = "lycan-modal-title";
    heading.textContent = title || "Confirm";
    var body = document.createElement("div");
    body.className = "lycan-modal-body";
    var tplId = trigger.getAttribute("lycan:modal-template");
    var tpl = tplId ? document.getElementById(tplId) : null;
    if (tpl && tpl.tagName === "TEMPLATE") {
      // Form-in-modal: clone the template (inputs named by state key).
      body.appendChild(tpl.content.cloneNode(true));
    } else {
      var msg = trigger.getAttribute("lycan:confirm") || "Are you sure you want to continue?";
      body.textContent = msg;
    }
    var foot = document.createElement("div");
    foot.className = "lycan-modal-actions";
    var cancel = document.createElement("button");
    cancel.type = "button";
    cancel.className = "lyv-btn lyv-btn-secondary lyv-btn-sm";
    cancel.textContent = "Cancel";
    var ok = document.createElement("button");
    ok.type = "button";
    ok.className = "lyv-btn lyv-btn-primary lyv-btn-sm";
    ok.textContent = "Confirm";
    function close() { if (overlay.parentNode) overlay.parentNode.removeChild(overlay); }
    cancel.addEventListener("click", close);
    overlay.addEventListener("click", function (ev) { if (ev.target === overlay) close(); });
    ok.addEventListener("click", function () {
      var updates = collectModels(root);
      // Collect modal form fields into the same state update map.
      body.querySelectorAll("input, select, textarea").forEach(function (field) {
        var name = field.getAttribute("name");
        if (!name) return;
        if (field.type === "checkbox") updates[name] = field.checked ? (field.value || "1") : "";
        else updates[name] = field.value;
      });
      close();
      lycanRun(root, act.method, act.param, updates, act.params);
    });
    foot.appendChild(cancel);
    foot.appendChild(ok);
    card.appendChild(heading);
    card.appendChild(body);
    card.appendChild(foot);
    overlay.appendChild(card);
    document.body.appendChild(overlay);
  }

  function scheduleLive(el, root, prop) {
    var ms = 0;
    var deb = el.getAttribute("lycan:debounce") || root.getAttribute("lycan:debounce") || "";
    if (deb) {
      var m = String(deb).match(/^([\d.]+)(ms|s)?$/);
      if (m) ms = parseFloat(m[1]) * ((m[2] === "s") ? 1000 : 1);
    } else if (el.tagName === "INPUT" && (el.type === "text" || el.type === "search" || el.type === "email")) {
      ms = 250;
    }
    var send = function () {
      var u = collectModels(root);
      u[prop] = el.value;
      lycanRun(root, "__sync", prop, u);
    };
    if (ms <= 0) { send(); return; }
    clearTimeout(el._lycanTimer);
    el._lycanTimer = setTimeout(send, ms);
  }

  document.addEventListener("input", function (e) {
    var el = e.target.closest("[lycan\\:model\\.live]");
    if (!el) return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var prop = el.getAttribute("lycan:model.live");
    scheduleLive(el, root, prop);
  });

  // Livewire-style change modifiers: .lazy / .change sync on change;
  // .blur syncs when the field loses focus; checkboxes always sync on change.
  document.addEventListener("change", function (e) {
    var el = e.target.closest("[lycan\\:model\\.lazy],[lycan\\:model\\.change],[lycan\\:model]");
    if (!el) return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var hasMod = el.hasAttribute("lycan:model.lazy") || el.hasAttribute("lycan:model.change");
    if (el.type !== "checkbox" && !hasMod) return;
    var prop = modelKey(el);
    if (!prop) return;
    lycanRun(root, "__sync", prop, collectModels(root));
  });

  document.addEventListener("blur", function (e) {
    var el = e.target.closest("[lycan\\:model\\.blur]");
    if (!el || !el.closest) return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var prop = el.getAttribute("lycan:model.blur");
    if (!prop) return;
    lycanRun(root, "__sync", prop, collectModels(root));
  }, true);

  document.addEventListener("submit", function (e) {
    var form = e.target.closest("[lycan\\:submit]");
    if (!form) return;
    var root = form.closest("[lycan\\:id]");
    if (!root) return;
    e.preventDefault();
    lycanRun(root, form.getAttribute("lycan:submit"), "", collectModels(root));
  });

  // Polling support: lycan:poll (5s default) or lycan:poll.<interval>
  // where interval is e.g. 500ms, 2s, 5m, 1h (Livewire wire:poll parity).
  function pollMs(suffix) {
    if (!suffix) return 5000;
    var m = suffix.match(/^([\d.]+)(ms|s|m|h)?$/);
    if (!m) return 5000;
    var n = parseFloat(m[1]);
    var unit = m[2] || "s";
    if (unit === "ms") return n;
    if (unit === "m") return n * 60000;
    if (unit === "h") return n * 3600000;
    return n * 1000;
  }

  // Code editor widgets: prefer CodeMirror (CDN) when available.
  document.querySelectorAll("textarea.lyv-code-input").forEach(function (ta) {
    if (typeof CodeMirror === "undefined") return;
    var cm = CodeMirror.fromTextArea(ta, { lineNumbers: true, mode: "htmlmixed", theme: "dracula" });
    ta.__cm = cm;
    cm.on("change", function () { ta.value = cm.getValue(); });
  });

  // Tags field: turn the comma-separated text input into an interactive
  // chip input. The backing input keeps the comma-joined value for the form.
  document.querySelectorAll("input.lyv-tags-input").forEach(function (input) {
    var wrap = document.createElement("div");
    wrap.className = "lyv-tags-field";
    var chips = document.createElement("div");
    chips.className = "lyv-tags-chips";
    var typing = document.createElement("input");
    typing.type = "text";
    typing.className = "lyv-tags-typing";
    typing.placeholder = input.getAttribute("placeholder") || "Add a tag";
    input.type = "hidden";
    wrap.appendChild(chips);
    wrap.appendChild(typing);
    input.parentNode.insertBefore(wrap, input);
    wrap.appendChild(input);
    function parse() {
      return input.value.split(",").map(function (s) { return s.trim(); }).filter(Boolean);
    }
    function render() {
      chips.innerHTML = "";
      parse().forEach(function (v) {
        var chip = document.createElement("span");
        chip.className = "lyv-tag";
        chip.textContent = v;
        var x = document.createElement("button");
        x.type = "button";
        x.className = "lyv-tag-remove";
        x.textContent = "×";
        x.addEventListener("click", function () {
          var rest = parse().filter(function (t) { return t !== v; });
          input.value = rest.join(",");
          render();
        });
        chip.appendChild(x);
        chips.appendChild(chip);
      });
    }
    function addTag(t) {
      t = (t || "").trim();
      if (!t) return;
      var vals = parse();
      if (vals.indexOf(t) === -1) vals.push(t);
      input.value = vals.join(",");
      render();
    }
    var addBtn = document.createElement("button");
    addBtn.type = "button";
    addBtn.className = "lyv-tag-add";
    addBtn.textContent = "Add";
    addBtn.addEventListener("click", function () {
      addTag(typing.value);
      typing.value = "";
      typing.focus();
    });
    typing.addEventListener("keydown", function (e) {
      if (e.key === "Enter" || e.key === ",") {
        e.preventDefault();
        e.stopPropagation();
        addTag(typing.value);
        typing.value = "";
      }
    });
    typing.addEventListener("keypress", function (e) {
      if (e.key === "Enter" || e.key === ",") { e.preventDefault(); }
    });
    wrap.insertBefore(addBtn, input);
    typing.addEventListener("blur", function () {
      if (typing.value.trim()) { addTag(typing.value); typing.value = ""; }
    });
    render();
  });

  // Sync rich editors, code editors, and tags fields to their backing inputs
  // before any form submit. Capture phase so this runs before the Lycan
  // submit handler collects models (and before a native browser submit).
  document.addEventListener("submit", function () {
    document.querySelectorAll("textarea.lyv-code-input").forEach(function (ta) {
      if (ta.__cm && typeof ta.__cm.getValue === "function") {
        ta.value = ta.__cm.getValue();
        if (typeof ta.__cm.save === "function") ta.__cm.save();
      }
    });
    document.querySelectorAll("[data-rich-editor]").forEach(function (editor) {
      var content = editor.querySelector("[data-rich-content]");
      var hidden = editor.querySelector(".lyv-rich-hidden");
      if (!content || !hidden) return;
      var tiptap = content.classList.contains("tiptap") ? content : content.querySelector(".tiptap");
      if (tiptap && tiptap.editor) { hidden.value = tiptap.editor.getHTML(); return; }
      hidden.value = content.innerHTML;
    });
    document.querySelectorAll(".lyv-tags-field").forEach(function (wrap) {
      var typing = wrap.querySelector(".lyv-tags-typing");
      var hidden = wrap.querySelector(".lyv-tags-input");
      if (!typing || !hidden) return;
      var t = (typing.value || "").trim();
      if (t) {
        var vals = hidden.value.split(",").map(function (s) { return s.trim(); }).filter(Boolean);
        if (vals.indexOf(t) === -1) vals.push(t);
        hidden.value = vals.join(",");
        typing.value = "";
      }
    });
  }, true);

  // Rich text editor widgets: TipTap (Livewire 4-style) via ESM, then Quill,
  // then the built-in contenteditable toolbar. The fallback toolbar + input
  // sync bind synchronously so the editor is usable immediately; TipTap is an
  // async upgrade that preserves whatever is in the content area at mount
  // time (previously it mounted with the stale hidden value and wiped edits).
  function initRichEditors(scope) {
    var root = scope || document;
    root.querySelectorAll("[data-rich-editor]").forEach(function (editor) {
      var content = editor.querySelector("[data-rich-content]");
      var hidden = editor.querySelector(".lyv-rich-hidden");
      if (!content || !hidden || editor.__richBound) return;
      editor.__richBound = true;
      function sync() { hidden.value = content.innerHTML; }
      content.addEventListener("input", sync);
      editor.querySelectorAll("[data-rich-cmd]").forEach(function (btn) {
        btn.addEventListener("click", function (e) {
          e.preventDefault();
          var cmd = btn.getAttribute("data-rich-cmd");
          var arg = btn.getAttribute("data-rich-arg");
          if (cmd === "createLink") {
            var url = window.prompt("URL:");
            if (url) document.execCommand("createLink", false, url);
          } else if (cmd === "formatBlock" && arg) {
            document.execCommand("formatBlock", false, "<" + arg + ">");
          } else if (cmd === "blockquote") {
            document.execCommand("formatBlock", false, "<blockquote>");
          } else {
            document.execCommand(cmd, false, null);
          }
          content.focus();
          sync();
        });
      });
      sync();
      if (editor.__richTiptap) return;
      editor.__richTiptap = true;
      (async function () {
        try {
          var core = await import("https://esm.sh/@tiptap/core@2");
          var starter = await import("https://esm.sh/@tiptap/starter-kit@2");
          if (core && starter) {
            var Editor = core.Editor;
            var StarterKit = starter.default || starter.StarterKit;
            var ed = new Editor({
              element: content,
              extensions: [StarterKit],
              content: content.innerHTML || "",
              onUpdate: function (props) { hidden.value = props.editor.getHTML(); }
            });
            content.__tiptap = ed;
            content.editor = ed;
            hidden.value = ed.getHTML();
            var tb = editor.querySelector(".lyv-rich-toolbar");
            if (tb) tb.style.display = "none";
            return;
          }
        } catch (e) {}
        // TipTap unavailable: the synchronous fallback above already works.
      })();
    });
  }
  initRichEditors(document);

  document.querySelectorAll("[lycan\\:id]").forEach(function (root) {
    var els = [root].concat(Array.prototype.slice.call(root.querySelectorAll("*")));
    els.forEach(function (el) {
      for (var i = 0; i < el.attributes.length; i++) {
        var an = el.attributes[i].name;
        if (an === "lycan:poll" || an.indexOf("lycan:poll.") === 0) {
          var suffix = an === "lycan:poll" ? "" : an.slice("lycan:poll.".length);
          var method = el.getAttribute(an) || "__poll";
          setInterval(function () {
            lycanRun(root, method, "", collectModels(root));
          }, pollMs(suffix));
        }
      }
    });
  });
})();
