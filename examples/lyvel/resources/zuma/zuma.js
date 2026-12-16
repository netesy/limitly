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

  // Global record search: debounced fetch against /zuma/search with a
  // keyboard-navigable dropdown (Filament-style command palette lite).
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
