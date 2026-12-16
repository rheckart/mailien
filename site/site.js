(function () {
  const root = document.documentElement;
  const toggle = document.getElementById('themeToggle');
  const saved = localStorage.getItem('mailien-site-theme');
  if (saved === 'light' || saved === 'dark') {
    root.setAttribute('data-theme', saved);
  }

  function syncToggleLabel() {
    if (!toggle) return;
    toggle.textContent = root.getAttribute('data-theme') === 'light' ? 'Dark' : 'Light';
  }
  syncToggleLabel();

  if (toggle) {
    toggle.addEventListener('click', function () {
      const next = root.getAttribute('data-theme') === 'light' ? 'dark' : 'light';
      root.setAttribute('data-theme', next);
      localStorage.setItem('mailien-site-theme', next);
      syncToggleLabel();
    });
  }

  // Mobile navigation toggle
  const navToggle = document.getElementById('navToggle');
  const navLinks = document.getElementById('primaryNav');
  if (navToggle && navLinks) {
    navToggle.addEventListener('click', function () {
      const isOpen = navLinks.classList.toggle('open');
      navToggle.setAttribute('aria-expanded', isOpen ? 'true' : 'false');
    });
    navLinks.querySelectorAll('a').forEach(function (link) {
      link.addEventListener('click', function () {
        navLinks.classList.remove('open');
        navToggle.setAttribute('aria-expanded', 'false');
      });
    });
  }

  // Screenshot tabs
  const tabs = document.querySelectorAll('.tab-btn');
  const img = document.getElementById('shotImg');
  const caption = document.getElementById('shotCaption');
  if (tabs.length && img && caption) {
    tabs.forEach(function (tab) {
      tab.addEventListener('click', function () {
        tabs.forEach(function (t) { t.setAttribute('aria-selected', 'false'); });
        tab.setAttribute('aria-selected', 'true');
        img.src = tab.dataset.shot;
        img.alt = 'Mailien ' + tab.textContent + ' screenshot';
        caption.textContent = tab.dataset.caption;
      });
    });
  }

  // Copy buttons
  document.querySelectorAll('.copy-btn').forEach(function (btn) {
    btn.addEventListener('click', async function () {
      const targetId = btn.getAttribute('data-copy-target');
      const sourceEl = targetId
        ? document.getElementById(targetId)
        : btn.parentElement.querySelector('pre');
      if (!sourceEl) return;
      const code = (sourceEl.textContent || '').trim();
      if (!code) return;
      try {
        await navigator.clipboard.writeText(code);
        btn.textContent = 'Copied';
        btn.classList.add('copied');
        setTimeout(function () {
          btn.textContent = 'Copy';
          btn.classList.remove('copied');
        }, 1600);
      } catch (_) {
        btn.textContent = 'Failed';
      }
    });
  });

  // Keep version and download URLs fresh from GitHub Releases API (only where rendered)
  const versionEls = document.querySelectorAll('[data-version]');
  const pkgEls = document.querySelectorAll('[data-pkg-link]');
  if (versionEls.length || pkgEls.length) {
    fetch('https://api.github.com/repos/rheckart/mailien/releases/latest', {
      headers: { 'Accept': 'application/vnd.github+json' }
    })
      .then(function (r) { return r.ok ? r.json() : null; })
      .then(function (rel) {
        if (!rel || !rel.tag_name) return;
        const tag = rel.tag_name;
        const pkgAsset = (rel.assets || []).find(function (a) {
          return a.name && a.name.endsWith('.pkg.tar.zst');
        });
        const sumsAsset = (rel.assets || []).find(function (a) {
          return a.name === 'SHA256SUMS';
        });
        versionEls.forEach(function (el) {
          el.textContent = tag;
        });
        if (pkgAsset && pkgAsset.browser_download_url) {
          pkgEls.forEach(function (el) {
            el.href = pkgAsset.browser_download_url;
          });
          document.querySelectorAll('[data-pacman-u]').forEach(function (el) {
            el.textContent =
              'curl -fLO ' + pkgAsset.browser_download_url + '\n' +
              'sudo pacman -U ./' + pkgAsset.name;
          });
        }
        if (sumsAsset && sumsAsset.browser_download_url) {
          document.querySelectorAll('[data-sums-link]').forEach(function (el) {
            el.href = sumsAsset.browser_download_url;
          });
        }
      })
      .catch(function () {});
  }
})();
