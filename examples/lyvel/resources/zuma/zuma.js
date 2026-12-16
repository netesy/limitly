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
