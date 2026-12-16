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

  async function lycanSend(root, method, param, updates) {
    var raw = root.getAttribute("lycan:snapshot");
    if (!raw) return;
    var snap = JSON.parse(raw);
    var headers = {
      "Content-Type": "application/json",
      "Accept": "application/json"
    };
    var csrf = getCsrfToken();
    if (csrf) headers["X-CSRF-Token"] = csrf;

    var res = await fetch("/lycan/update", {
      method: "POST",
      headers: headers,
      body: JSON.stringify({
        snapshot: snap,
        method: method || "",
        param: param || "",
        updates: updates || {}
      })
    });
    if (!res.ok) return;
    var data = await res.json();
    if (data && data.snapshot) {
      root.setAttribute("lycan:snapshot", JSON.stringify(data.snapshot));
    }
    if (data && data.html) {
      var tmp = document.createElement("div");
      tmp.innerHTML = data.html;
      var nextRoot = tmp.firstElementChild;
      if (nextRoot) {
        morphChildren(root, nextRoot);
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
      var content = String(reader.result || "");
      var headers = { "Content-Type": "application/json" };
      var csrf = getCsrfToken();
      if (csrf) headers["X-CSRF-Token"] = csrf;
      fetch("/lycan/upload", {
        method: "POST",
        headers: headers,
        body: JSON.stringify({ filename: file.name, content: content })
      }).then(function (r) { return r.json(); }).then(function (up) {
        if (!up || !up.path) return;
        var u = collectModels(root);
        u[prop] = up.path;
        lycanSend(root, "__sync", prop, u);
      }).catch(function () {});
    };
    reader.readAsText(file);
  });

  function collectModels(root) {
    var u = {};
    var groups = {};
    root.querySelectorAll("[lycan\\:model],[lycan\\:model\\.live]").forEach(function (el) {
      var k = el.getAttribute("lycan:model") || el.getAttribute("lycan:model.live");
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
    var m = expr;
    var p = "";
    var idx = expr.indexOf("(");
    if (idx > 0) {
      m = expr.slice(0, idx);
      p = expr.slice(idx + 1, expr.lastIndexOf(")")).replace(/^['"]|['"]$/g, "");
    }
    lycanSend(root, m.trim(), p, collectModels(root));
  });

  document.addEventListener("input", function (e) {
    var el = e.target.closest("[lycan\\:model\\.live]");
    if (!el) return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var prop = el.getAttribute("lycan:model.live");
    var u = collectModels(root);
    u[prop] = el.value;
    lycanSend(root, "__sync", prop, u);
  });

  // Checkbox models submit on change (supports grouped selections).
  document.addEventListener("change", function (e) {
    var el = e.target.closest("[lycan\\:model]");
    if (!el || el.type !== "checkbox") return;
    var root = el.closest("[lycan\\:id]");
    if (!root) return;
    var prop = el.getAttribute("lycan:model");
    lycanSend(root, "__sync", prop, collectModels(root));
  });

  document.addEventListener("submit", function (e) {
    var form = e.target.closest("[lycan\\:submit]");
    if (!form) return;
    var root = form.closest("[lycan\\:id]");
    if (!root) return;
    e.preventDefault();
    lycanSend(root, form.getAttribute("lycan:submit"), "", collectModels(root));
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

  document.querySelectorAll("[lycan\\:id]").forEach(function (root) {
    var els = [root].concat(Array.prototype.slice.call(root.querySelectorAll("*")));
    els.forEach(function (el) {
      for (var i = 0; i < el.attributes.length; i++) {
        var an = el.attributes[i].name;
        if (an === "lycan:poll" || an.indexOf("lycan:poll.") === 0) {
          var suffix = an === "lycan:poll" ? "" : an.slice("lycan:poll.".length);
          var method = el.getAttribute(an) || "__poll";
          setInterval(function () {
            lycanSend(root, method, "", collectModels(root));
          }, pollMs(suffix));
        }
      }
    });
  });
})();
