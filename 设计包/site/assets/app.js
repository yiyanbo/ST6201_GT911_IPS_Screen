/* ==========================================================================
   文档站运行时
   - Markdown 渲染（marked，本地 vendor，离线可用）
   - 标题锚点 / 页内大纲 / 滚动跟随
   - 抽屉导航 / 主题切换 / 阅读进度 / Mermaid 按需渲染
   ========================================================================== */
(function () {
  'use strict';

  var root = document.documentElement;
  var body = document.body;

  /* ---------------- 主题 ---------------- */
  var THEME_KEY = 'dash-design-doc-theme';

  function systemTheme() {
    return (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches)
      ? 'dark' : 'light';
  }

  function applyTheme(t) {
    root.setAttribute('data-theme', t);
    var btn = document.getElementById('themeBtn');
    if (btn) {
      btn.setAttribute('aria-label', t === 'dark' ? '切换到浅色主题' : '切换到深色主题');
      btn.innerHTML = t === 'dark'
        ? '<svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="4.2"/><path d="M12 2.4v2.3M12 19.3v2.3M4.2 4.2l1.6 1.6M18.2 18.2l1.6 1.6M2.4 12h2.3M19.3 12h2.3M4.2 19.8l1.6-1.6M18.2 5.8l1.6-1.6"/></svg>'
        : '<svg viewBox="0 0 24 24"><path d="M20.5 14.3A8.5 8.5 0 1 1 9.7 3.5a7 7 0 0 0 10.8 10.8Z"/></svg>';
    }
    var meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', t === 'dark' ? '#14171b' : '#ffffff');
  }

  applyTheme(localStorage.getItem(THEME_KEY) || systemTheme());

  /* ---------------- 工具 ---------------- */
  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
  }

  function slugify(text, used) {
    var s = (text || '').trim().toLowerCase()
      .replace(/^[\d]+[.、]\s*/, '')
      .replace(/[\s\u3000]+/g, '-')
      .replace(/[^0-9a-z\u4e00-\u9fa5\-_.]/g, '')
      .replace(/-{2,}/g, '-')
      .replace(/^-+|-+$/g, '');
    if (!s) s = 'sec';
    if (s.length > 58) s = s.slice(0, 58).replace(/-+$/, '');
    var base = s, i = 2;
    while (used[s]) { s = base + '-' + i; i++; }
    used[s] = true;
    return s;
  }

  /* ---------------- Markdown 渲染 ---------------- */
  if (typeof marked === 'undefined') {
    var m0 = document.getElementById('md');
    if (m0) m0.innerHTML = '<p style="color:#b3261e">Markdown 解析器未加载：assets/vendor/marked.min.js 缺失。</p>';
    return;
  }

  marked.setOptions({ gfm: true, breaks: false, headerIds: false, mangle: false });

  var used = {};
  var containers = Array.prototype.slice.call(document.querySelectorAll('[data-json]'));

  containers.forEach(function (el) {
    var src = document.getElementById(el.getAttribute('data-json'));
    if (!src) return;
    var text;
    try { text = JSON.parse(src.textContent); }
    catch (e) {
      el.innerHTML = '<p style="color:#b3261e">内容解析失败：' + escapeHtml(e.message) + '</p>';
      return;
    }
    el.innerHTML = marked.parse(text);

    // 表格横向滚动
    Array.prototype.forEach.call(el.querySelectorAll('table'), function (tb) {
      if (tb.parentNode && tb.parentNode.classList && tb.parentNode.classList.contains('table-wrap')) return;
      var wrap = document.createElement('div');
      wrap.className = 'table-wrap';
      tb.parentNode.insertBefore(wrap, tb);
      wrap.appendChild(tb);
    });

    // 外链新窗口
    Array.prototype.forEach.call(el.querySelectorAll('a[href^="http"]'), function (a) {
      a.target = '_blank';
      a.rel = 'noopener noreferrer';
    });
  });

  /* ---------------- 标题锚点（静态与渲染后统一处理） ---------------- */
  var anchors = Array.prototype.slice.call(
    document.querySelectorAll('#main h2, #main h3, #main h4')
  );

  anchors.forEach(function (h) {
    var label = h.textContent.replace(/\s*#\s*$/, '').trim();
    if (!h.id) h.id = slugify(label, used);
    else used[h.id] = true;

    var a = document.createElement('a');
    a.className = 'anchor';
    a.href = '#' + h.id;
    a.setAttribute('aria-hidden', 'true');
    a.setAttribute('tabindex', '-1');
    a.textContent = '#';
    h.appendChild(a);
  });

  /* ---------------- 页内大纲 ---------------- */
  var tocList = document.getElementById('tocList');
  var tocItems = [];

  if (tocList) {
    anchors.forEach(function (h) {
      if (h.tagName === 'H4') return;
      if (h.closest('details')) return;          // 折叠内容不进大纲
      var lvl = h.tagName === 'H2' ? 2 : 3;
      var label = h.textContent.replace(/\s*#\s*$/, '').trim();
      var li = document.createElement('li');
      li.className = 'lvl-' + lvl;
      var a = document.createElement('a');
      a.href = '#' + h.id;
      a.textContent = label;
      li.appendChild(a);
      tocList.appendChild(li);
      tocItems.push({ el: h, link: a });
    });

    if (!tocItems.length) {
      var empty = tocList.parentNode;
      if (empty) empty.style.display = 'none';
    }
  }

  /* ---------------- 滚动状态 ---------------- */
  var progress = document.getElementById('progress');
  var toTop = document.getElementById('toTop');
  var topbarH = parseInt(getComputedStyle(root).getPropertyValue('--topbar-h'), 10) || 56;
  var ticking = false;

  function updateScrollState() {
    var y = window.pageYOffset || document.documentElement.scrollTop;
    var h = document.documentElement.scrollHeight - window.innerHeight;

    if (progress) progress.style.width = (h > 0 ? Math.min(100, (y / h) * 100) : 0) + '%';
    if (toTop) toTop.classList.toggle('show', y > 640);

    if (tocItems.length) {
      var line = y + topbarH + 28;
      var current = tocItems[0];
      for (var i = 0; i < tocItems.length; i++) {
        if (tocItems[i].el.getBoundingClientRect().top + y <= line) current = tocItems[i];
        else break;
      }
      tocItems.forEach(function (it) {
        it.link.classList.toggle('is-active', it === current);
      });
    }
    ticking = false;
  }

  var scrollHandler = function () {
    if (!ticking) { ticking = true; requestAnimationFrame(updateScrollState); }
  };
  window.addEventListener('scroll', scrollHandler, { passive: true });
  window.addEventListener('resize', function () {
    topbarH = parseInt(getComputedStyle(root).getPropertyValue('--topbar-h'), 10) || 56;
    updateScrollState();
  });

  /* ---------------- 大纲点击 ---------------- */
  if (tocList) {
    tocList.addEventListener('click', function (e) {
      var a = e.target.closest('a');
      if (!a) return;
      var id = decodeURIComponent(a.getAttribute('href').slice(1));
      var target = document.getElementById(id);
      if (!target) return;
      e.preventDefault();
      target.scrollIntoView({ behavior: 'smooth', block: 'start' });
      if (history.replaceState) history.replaceState(null, '', '#' + id);
    });
  }

  /* ---------------- 移动端抽屉 ---------------- */
  var menuBtn = document.getElementById('menuBtn');
  var scrim = document.getElementById('scrim');
  var sidebar = document.getElementById('sidebar');

  function closeDrawer() {
    body.classList.remove('drawer-open');
    if (menuBtn) menuBtn.setAttribute('aria-expanded', 'false');
  }

  if (menuBtn) menuBtn.addEventListener('click', function () {
    var open = body.classList.toggle('drawer-open');
    menuBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
  });
  if (scrim) scrim.addEventListener('click', closeDrawer);
  if (sidebar) sidebar.addEventListener('click', function (e) {
    if (e.target.closest('a') && window.innerWidth <= 860) closeDrawer();
  });
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Escape') closeDrawer();
  });
  window.addEventListener('resize', function () {
    if (window.innerWidth > 860) closeDrawer();
  });

  /* ---------------- 主题按钮 ---------------- */
  var themeBtn = document.getElementById('themeBtn');
  if (themeBtn) themeBtn.addEventListener('click', function () {
    var next = root.getAttribute('data-theme') === 'dark' ? 'light' : 'dark';
    localStorage.setItem(THEME_KEY, next);
    applyTheme(next);
    if (mermaidReady) renderMermaid(true);
  });

  if (toTop) toTop.addEventListener('click', function () {
    window.scrollTo({ top: 0, behavior: 'smooth' });
  });

  /* ---------------- Mermaid（按需加载，仅含图页面） ---------------- */
  // 把 ```mermaid 代码块替换为渲染容器，源码保存在 data-src
  Array.prototype.forEach.call(document.querySelectorAll('code.language-mermaid'), function (code) {
    var pre = code.parentNode;
    var host = document.createElement('div');
    host.className = 'mermaid';
    host.setAttribute('data-src', code.textContent);
    host.innerHTML = '<pre style="text-align:left;margin:0;background:none;border:0;overflow:auto"><code>' +
      escapeHtml(code.textContent) + '</code></pre>';
    pre.parentNode.insertBefore(host, pre);
    pre.parentNode.removeChild(pre);
  });

  var mermaidHosts = Array.prototype.slice.call(document.querySelectorAll('.mermaid'));
  var mermaidReady = false;

  function mermaidFallback(host) {
    var src = host.getAttribute('data-src') || '';
    host.innerHTML = '<pre style="text-align:left;margin:0;background:none;border:0;overflow:auto"><code>' +
      escapeHtml(src) + '</code></pre>';
  }

  function renderMermaid(force) {
    var dark = root.getAttribute('data-theme') === 'dark';
    mermaidHosts.forEach(function (host, idx) {
      if (host.getAttribute('data-rendered') === '1' && !force) return;
      var src = host.getAttribute('data-src') || '';
      if (!src.trim()) return;
      host.innerHTML = '';
      host.setAttribute('data-rendered', '0');
      try {
        window.mermaid.initialize({
          startOnLoad: false,
          theme: dark ? 'dark' : 'base',
          securityLevel: 'loose',
          fontFamily: getComputedStyle(body).fontFamily,
          flowchart: { curve: 'basis', useMaxWidth: true },
          state: { useMaxWidth: true },
          themeVariables: dark
            ? { primaryColor: '#1b2739', primaryTextColor: '#e7eaf0', primaryBorderColor: '#4a5c78',
                lineColor: '#8fa0b8', secondaryColor: '#21262d', tertiaryColor: '#191d22' }
            : { primaryColor: '#eef4ff', primaryTextColor: '#16191d', primaryBorderColor: '#9dbcf0',
                lineColor: '#5a6b82', secondaryColor: '#f6f8fa', tertiaryColor: '#ffffff' }
        });
        window.mermaid.render('mmd-' + idx + '-' + (force ? 'r' : 'i') + Date.now().toString(36), src)
          .then(function (res) {
            host.innerHTML = res.svg;
            host.setAttribute('data-rendered', '1');
            if (res.bindFunctions) res.bindFunctions(host);
            updateScrollState();
          })
          .catch(function () { mermaidFallback(host); host.setAttribute('data-rendered', '1'); });
      } catch (err) {
        mermaidFallback(host);
        host.setAttribute('data-rendered', '1');
      }
    });
  }

  if (mermaidHosts.length) {
    mermaidHosts.forEach(function (host) {
      var code = host.querySelector('code');
      if (code && !host.getAttribute('data-src')) host.setAttribute('data-src', code.textContent);
    });
    var s = document.createElement('script');
    s.src = 'assets/vendor/mermaid.min.js';
    s.onload = function () { mermaidReady = true; renderMermaid(false); };
    s.onerror = function () { mermaidHosts.forEach(mermaidFallback); };
    document.head.appendChild(s);
  }

  /* ---------------- 带 hash 打开时定位 ---------------- */
  function revealAndScroll(id) {
    var el = document.getElementById(id);
    if (!el) return false;
    var d = el.closest('details');
    while (d) { d.open = true; d = d.parentElement ? d.parentElement.closest('details') : null; }
    el.scrollIntoView({ block: 'start', behavior: 'instant' });
    return true;
  }

  if (location.hash.length > 1) {
    var id0 = decodeURIComponent(location.hash.slice(1));
    setTimeout(function () { revealAndScroll(id0); }, 80);
  }

  updateScrollState();

  /* ---------------- 键盘左右翻页 ---------------- */
  var prevLink = document.querySelector('.pager a.prev');
  var nextLink = document.querySelector('.pager a.next');
  document.addEventListener('keydown', function (e) {
    if (e.metaKey || e.ctrlKey || e.altKey || e.shiftKey) return;
    var tag = (e.target.tagName || '').toLowerCase();
    if (tag === 'input' || tag === 'textarea' || tag === 'select' || e.target.isContentEditable) return;
    if (e.key === 'ArrowLeft' && prevLink) location.href = prevLink.getAttribute('href');
    else if (e.key === 'ArrowRight' && nextLink) location.href = nextLink.getAttribute('href');
  });

  body.classList.add('is-ready');
})();
