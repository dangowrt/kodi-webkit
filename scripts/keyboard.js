(function () {
  var post = window.webkit.messageHandlers.kodikeyboard;
  var typed = ['text', 'search', 'url', 'tel', 'email', 'password', 'number'];
  function focused() {
    var a = document.activeElement;
    while (a && a.shadowRoot && a.shadowRoot.activeElement)
      a = a.shadowRoot.activeElement;
    return a;
  }
  function text(a, target) {
    if (a instanceof HTMLInputElement) {
      if (target !== a || typed.indexOf(a.type) < 0 || a.readOnly || a.disabled)
        return null;
      return a.type === 'password' ? '' : a.value;
    }
    if (a instanceof HTMLTextAreaElement)
      return target !== a || a.readOnly || a.disabled ? null : a.value;
    if (a.isContentEditable && target.isContentEditable && a.contains(target))
      return a.innerText;
    return null;
  }
  window.addEventListener('click', function (e) {
    var a, t;
    if (!e.isTrusted)
      return;
    a = focused();
    if (!a || a.inputMode === 'none')
      return;
    t = text(a, e.composedPath()[0]);
    if (t !== null)
      post.postMessage(t);
  }, true);
})();
