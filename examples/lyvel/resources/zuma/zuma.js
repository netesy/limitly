(function () {
  function showToast(message) {
    var el = document.createElement("div");
    el.className = "zuma-toast";
    el.textContent = message;
    document.body.appendChild(el);
    requestAnimationFrame(function () {
      el.classList.add("is-visible");
    });
    setTimeout(function () {
      el.classList.remove("is-visible");
      setTimeout(function () {
        if (el.parentNode) el.parentNode.removeChild(el);
      }, 250);
    }, 2400);
  }

  // Lycan dispatches `zuma:deleted` after a table delete action completes.
  window.addEventListener("zuma:deleted", function () {
    showToast("Record deleted");
  });

  // Lycan dispatches `zuma:bulk-deleted` after a bulk delete completes.
  window.addEventListener("zuma:bulk-deleted", function () {
    showToast("Records deleted");
  });

  window.addEventListener("zuma:restored", function () { showToast("Record restored"); });
  window.addEventListener("zuma:force-deleted", function () { showToast("Record permanently deleted"); });
  window.addEventListener("zuma:bulk-restored", function () { showToast("Records restored"); });
  window.addEventListener("zuma:bulk-force-deleted", function () { showToast("Records permanently deleted"); });
  window.addEventListener("zuma:denied", function () { showToast("You are not authorized to do that"); });
  window.addEventListener("zuma:replicated", function () { showToast("Record replicated"); });

  // Custom bulk actions dispatch `zuma:bulk-result` with {message} params.
  window.addEventListener("zuma:bulk-result", function (ev) {
    var msg = (ev && ev.detail && ev.detail.message) ? ev.detail.message : "Done";
    showToast(msg);
  });

  // Repeater block types: switching the type select shows only that
  // block's field group. Delegated so it survives Lycan morphs.
  document.addEventListener("change", function (ev) {
    var sel = ev.target.closest ? ev.target.closest("select[data-block-type]") : null;
    if (!sel) return;
    var row = sel.closest("[data-block-row]");
    if (!row) return;
    var slug = sel.value;
    row.querySelectorAll("[data-block-fields]").forEach(function (group) {
      group.style.display = group.getAttribute("data-block-fields") === slug ? "" : "none";
    });
  });

  // Repeater form fields: add/remove rows and keep the hidden JSON input in
  // sync. Delegated at document level so nested repeaters and rows cloned
  // from templates after Lycan morphs stay bound. syncAncestors walks up so
  // an inner repeater's JSON propagates into outer row objects.
  function syncRepeater(wrap) {
    var input = wrap.querySelector("[data-repeater-input]");
    var rows = wrap.querySelector(".lyv-repeater-rows");
    if (!input || !rows) return;
    var items = [];
    rows.querySelectorAll(".lyv-repeater-row").forEach(function (row) {
      var obj = {};
      row.querySelectorAll("[data-rf]").forEach(function (field) {
        // Skip inputs belonging to a nested repeater's own rows; the nested
        // repeater's hidden input (data-repeater-input, no rows ancestor of
        // its own) is picked up as this cell's JSON value instead.
        var near = field.closest(".lyv-repeater-rows");
        if (near !== null && near !== rows) return;
        if (field.type === "checkbox") obj[field.getAttribute("data-rf")] = field.checked ? (field.value || "1") : "";
        else obj[field.getAttribute("data-rf")] = field.value;
      });
      items.push(obj);
    });
    input.value = JSON.stringify(items);
  }

  function syncAncestors(el) {
    var wrap = el && el.closest ? el.closest("[data-repeater]") : null;
    while (wrap) {
      syncRepeater(wrap);
      wrap = wrap.parentElement ? wrap.parentElement.closest("[data-repeater]") : null;
    }
  }

  document.addEventListener("input", function (e) {
    var el = e.target;
    if (el && el.hasAttribute && (el.hasAttribute("data-rf") || el.hasAttribute("data-repeater-input"))) {
      syncAncestors(el);
    }
  });

  document.addEventListener("click", function (e) {
    var wrap = e.target.closest ? e.target.closest("[data-repeater]") : null;
    if (!wrap) return;
    var rows = wrap.querySelector(".lyv-repeater-rows");
    var tpl = wrap.querySelector("template[data-repeater-template]");
    if (!rows) return;
    var add = e.target.closest("[data-repeater-add]");
    if (add && tpl) {
      e.preventDefault();
      var node = tpl.content.firstElementChild.cloneNode(true);
      rows.appendChild(node);
      syncAncestors(rows);
      return;
    }
    var rem = e.target.closest("[data-repeater-remove]");
    if (rem) {
      e.preventDefault();
      var row = rem.closest(".lyv-repeater-row");
      if (row && rows.querySelectorAll(".lyv-repeater-row").length > 1) {
        row.parentNode.removeChild(row);
      } else if (row) {
        row.querySelectorAll("[data-rf]").forEach(function (f) {
          if (f.type === "checkbox") f.checked = false; else f.value = "";
        });
      }
      syncAncestors(rows);
    }
  });

  // Initial sync for repeaters present at page load.
  document.addEventListener("DOMContentLoaded", function () {
    document.querySelectorAll("[data-repeater]").forEach(syncRepeater);
  });

  // Column drag & drop: reorder .lyv-col-item entries inside the Columns
  // panel, then persist the order via a set_order table action.
  var colDragKey = null;
  document.addEventListener("dragstart", function (e) {
    var item = e.target.closest ? e.target.closest(".lyv-col-item") : null;
    if (!item) return;
    colDragKey = item.getAttribute("data-col-key");
    e.dataTransfer.effectAllowed = "move";
    try { e.dataTransfer.setData("text/plain", colDragKey); } catch (err) {}
  });
  document.addEventListener("dragover", function (e) {
    var item = e.target.closest ? e.target.closest(".lyv-col-item") : null;
    if (!item || !colDragKey) return;
    e.preventDefault();
    e.dataTransfer.dropEffect = "move";
    item.classList.add("lyv-col-drop");
  });
  document.addEventListener("dragleave", function (e) {
    var item = e.target.closest ? e.target.closest(".lyv-col-item") : null;
    if (item) item.classList.remove("lyv-col-drop");
  });
  document.addEventListener("drop", function (e) {
    var item = e.target.closest ? e.target.closest(".lyv-col-item") : null;
    if (!item || !colDragKey) return;
    e.preventDefault();
    document.querySelectorAll(".lyv-col-drop").forEach(function (n) { n.classList.remove("lyv-col-drop"); });
    var panel = item.closest(".lyv-col-toggle-panel");
    if (!panel) { colDragKey = null; return; }
    var dragged = panel.querySelector('.lyv-col-item[data-col-key="' + colDragKey + '"]');
    if (!dragged || dragged === item) { colDragKey = null; return; }
    var items = Array.prototype.slice.call(panel.querySelectorAll(".lyv-col-item"));
    var fromIdx = items.indexOf(dragged);
    var toIdx = items.indexOf(item);
    if (fromIdx < 0 || toIdx < 0) { colDragKey = null; return; }
    if (fromIdx < toIdx) { panel.insertBefore(dragged, item.nextSibling); }
    else { panel.insertBefore(dragged, item); }
    var keys = Array.prototype.map.call(panel.querySelectorAll(".lyv-col-item"), function (n) {
      return n.getAttribute("data-col-key");
    });
    var root = panel.closest("[lycan\\:id]");
    colDragKey = null;
    if (!root) return;
    // Persist via the lycan update endpoint (same payload shape as lycan.js).
    var raw = root.getAttribute("lycan:snapshot");
    if (!raw) return;
    var snap;
    try { snap = JSON.parse(raw); } catch (err) { return; }
    var headers = { "Content-Type": "application/json", "Accept": "application/json" };
    var meta = document.querySelector('meta[name="csrf-token"]');
    var csrfInput = document.querySelector('input[name="csrf_token"]');
    var csrf = (meta && meta.content) || (csrfInput && csrfInput.value) || "";
    if (csrf) headers["X-CSRF-Token"] = csrf;
    fetch("/lycan/update", {
      method: "POST",
      headers: headers,
      body: JSON.stringify({ snapshot: snap, method: "set_order", param: keys.join(","), updates: {} })
    }).then(function (res) {
      if (!res.ok) return null;
      return res.json();
    }).then(function (data) {
      if (data && data.snapshot) {
        root.setAttribute("lycan:snapshot", JSON.stringify(data.snapshot));
      }
    }).catch(function () {});
  });

  document.addEventListener("DOMContentLoaded", function () {
    // Form tabs: switch panels.
    document.querySelectorAll("[data-lyv-tabs]").forEach(function (tabs) {
      tabs.querySelectorAll("[data-lyv-tab]").forEach(function (btn) {
        btn.addEventListener("click", function () {
          var idx = btn.getAttribute("data-lyv-tab");
          tabs.querySelectorAll("[data-lyv-tab]").forEach(function (b) {
            b.classList.toggle("is-active", b === btn);
          });
          tabs.querySelectorAll("[data-lyv-panel]").forEach(function (p) {
            p.classList.toggle("is-active", p.getAttribute("data-lyv-panel") === idx);
          });
        });
      });
    });

    // Form wizard: next/back between steps.
    document.querySelectorAll("[data-lyv-wizard]").forEach(function (wiz) {
      var steps = Array.from(wiz.querySelectorAll("[data-lyv-step]"));
      function show(i) {
        steps.forEach(function (s, j) { s.classList.toggle("is-active", j === i); });
      }
      wiz.querySelectorAll("[data-wizard-next]").forEach(function (btn) {
        btn.addEventListener("click", function () {
          var step = btn.closest("[data-lyv-step]");
          var i = steps.indexOf(step);
          if (i >= 0 && i < steps.length - 1) show(i + 1);
        });
      });
      wiz.querySelectorAll("[data-wizard-prev]").forEach(function (btn) {
        btn.addEventListener("click", function () {
          var step = btn.closest("[data-lyv-step]");
          var i = steps.indexOf(step);
          if (i > 0) show(i - 1);
        });
      });
    });
  });

  // Global record search: debounced fetch against /zuma/search with a
  // keyboard-navigable dropdown (command palette).
  document.addEventListener("DOMContentLoaded", function () {
    var input = document.getElementById("zuma-gsearch");
    var box = document.getElementById("zuma-gsearch-results");
    if (!input || !box) return;
    var timer = null;
    var active = -1;

    function hide() { box.hidden = true; active = -1; }

    function render(items) {
      box.innerHTML = "";
      if (!items.length) {
        var e = document.createElement("div");
        e.className = "lyv-gsearch-empty";
        e.textContent = "No records found";
        box.appendChild(e);
      } else {
        items.forEach(function (it, i) {
          var a = document.createElement("a");
          a.className = "lyv-gsearch-item";
          a.href = it.url;
          var l = document.createElement("span");
          l.className = "gs-label"; l.textContent = it.label;
          var s = document.createElement("span");
          s.className = "gs-sub"; s.textContent = it.resource + " · #" + it.id;
          a.appendChild(l); a.appendChild(s);
          a.addEventListener("mouseenter", function () { setActive(i); });
          box.appendChild(a);
        });
      }
      box.hidden = false;
    }

    function setActive(i) {
      var links = box.querySelectorAll(".lyv-gsearch-item");
      links.forEach(function (el, j) { el.style.background = j === i ? "var(--lyv-hover, #f3f4f6)" : ""; });
      active = i;
    }

    function search(q) {
      fetch("/admin/global-search?q=" + encodeURIComponent(q), { credentials: "same-origin" })
        .then(function (r) { return r.json(); })
        .then(function (items) { render(items); })
        .catch(hide);
    }

    input.addEventListener("input", function () {
      var q = input.value.trim();
      clearTimeout(timer);
      if (q.length < 2) { hide(); return; }
      timer = setTimeout(function () { search(q); }, 250);
    });
    input.addEventListener("keydown", function (ev) {
      var links = box.querySelectorAll(".lyv-gsearch-item");
      if (ev.key === "Escape") { hide(); input.blur(); }
      else if (ev.key === "ArrowDown" && links.length) { ev.preventDefault(); setActive(Math.min(active + 1, links.length - 1)); }
      else if (ev.key === "ArrowUp" && links.length) { ev.preventDefault(); setActive(Math.max(active - 1, 0)); }
      else if (ev.key === "Enter" && active >= 0 && links[active]) { window.location.href = links[active].href; }
    });
    document.addEventListener("click", function (ev) {
      if (!document.getElementById("zuma-gsearch-wrap").contains(ev.target)) hide();
    });
  });

  // Flash banners fade out on their own after a few seconds.
  document.addEventListener("DOMContentLoaded", function () {
    var flashes = document.querySelectorAll("[data-zuma-flash]");
    flashes.forEach(function (flash) {
      setTimeout(function () {
        flash.style.transition = "opacity .3s ease, transform .3s ease";
        flash.style.opacity = "0";
        flash.style.transform = "translateY(-4px)";
        setTimeout(function () {
          if (flash.parentNode) flash.parentNode.removeChild(flash);
        }, 350);
      }, 4000);
    });
  });

  // Chart.js dashboard widgets: each canvas carries a JSON config in
  // data-zuma-chart. Chart.js is loaded via CDN on the dashboard page.
  function initZumaCharts() {
    if (typeof Chart === "undefined") return;
    document.querySelectorAll("canvas[data-zuma-chart]").forEach(function (c) {
      if (c._zumaChart) return;
      var cfg = null;
      try { cfg = JSON.parse(c.getAttribute("data-zuma-chart")); } catch (e) { return; }
      c._zumaChart = new Chart(c.getContext("2d"), cfg);
    });
  }
  document.addEventListener("DOMContentLoaded", initZumaCharts);

  // Give reactive buttons a subtle pending state while the round trip runs.
  document.addEventListener("click", function (e) {
    var btn = e.target.closest("[lycan\\:click]");
    if (!btn || btn.hasAttribute("lycan:confirm") || btn.disabled) return;
    btn.classList.add("zuma-pending");
    setTimeout(function () {
      btn.classList.remove("zuma-pending");
    }, 600);
  });
})();
