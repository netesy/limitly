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

  // Repeater form fields: add/remove rows and keep the hidden JSON input in sync.
  document.addEventListener("DOMContentLoaded", function () {
    document.querySelectorAll("[data-repeater]").forEach(function (wrap) {
      var input = wrap.querySelector("[data-repeater-input]");
      var rows = wrap.querySelector(".lyv-repeater-rows");
      var tpl = wrap.querySelector("template[data-repeater-template]");
      if (!input || !rows || !tpl) return;

      function sync() {
        var items = [];
        rows.querySelectorAll(".lyv-repeater-row").forEach(function (row) {
          var obj = {};
          row.querySelectorAll("[data-rf]").forEach(function (field) {
            obj[field.getAttribute("data-rf")] = field.value;
          });
          items.push(obj);
        });
        input.value = JSON.stringify(items);
      }

      wrap.addEventListener("input", sync);
      wrap.addEventListener("click", function (ev) {
        var add = ev.target.closest("[data-repeater-add]");
        if (add) {
          ev.preventDefault();
          var node = tpl.content.firstElementChild.cloneNode(true);
          rows.appendChild(node);
          sync();
          return;
        }
        var rem = ev.target.closest("[data-repeater-remove]");
        if (rem) {
          ev.preventDefault();
          var row = rem.closest(".lyv-repeater-row");
          if (row && rows.querySelectorAll(".lyv-repeater-row").length > 1) {
            row.parentNode.removeChild(row);
          } else if (row) {
            row.querySelectorAll("[data-rf]").forEach(function (f) { f.value = ""; });
          }
          sync();
        }
      });
      sync();
    });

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
      fetch("/zuma/search?q=" + encodeURIComponent(q), { credentials: "same-origin" })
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
