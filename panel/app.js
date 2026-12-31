(function () {
  var C = 2 * Math.PI * 42;   // 264

  function setRing(barId, txtId, pct, label) {
    var bar = document.getElementById(barId);
    var txt = document.getElementById(txtId);
    var p = Math.max(0, Math.min(100, isFinite(pct) ? pct : 0));
    if (bar) bar.setAttribute('stroke-dashoffset', (C * (1 - p / 100)).toFixed(1));
    if (txt) txt.textContent = label != null ? label : (Math.round(p) + '%');
  }

  function txt(id, s) {
    var el = document.getElementById(id);
    if (el) el.textContent = s;
  }

  function render(d) {
    setRing('cpu-bar', 'cpu-val', d.cpu, Math.round(d.cpu) + '%');
    txt('cpu-temp', d.temp == null ? '-' : (d.temp + '°C'));
    setRing('mem-bar', 'mem-val', d.mem.percent, Math.round(d.mem.percent) + '%');
    txt('mem-used', d.mem.used_gb + ' GB');
    setRing('gpu-bar', 'gpu-val', d.gpu, Math.round(d.gpu) + '%');
    txt('gpu-mhz', d.gpu_mhz ? (d.gpu_mhz + ' MHz') : (d.gpu_src || '-'));
    var npu = (d.npu == null) ? null : d.npu;
    setRing('npu-bar', 'npu-val', npu == null ? 0 : npu, npu == null ? '--' : (Math.round(npu) + '%'));
    txt('npu-src', npu == null ? '不可用' : (d.npu_src || 'galcore'));
    var v = d.vpu || {};
    var load = v.load || 0;
    setRing('vpu-bar', 'vpu-val', load, Math.round(load) + '%');
    if (v.active) {
      txt('vpu-codec', (v.codec || '硬解').toUpperCase() + ' ' + v.w + 'x' + v.h);
      txt('vpu-fps', (v.fps || 0) + ' fps');
    } else {
      txt('vpu-codec', '空闲');
      txt('vpu-fps', '0 fps');
    }
    txt('foot', 'GPU ' + (d.gpu_mhz ? d.gpu_mhz + 'MHz' : '-') + ' · NPU ' + (npu == null ? '-' : Math.round(npu) + '%') + ' · VPU ' + (v.active ? '硬解中' : '空闲') + ' · 每 2 秒刷新');
  }

  function fetchStatus() {
    fetch('api/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(render)
      .catch(function () { txt('foot', '数据暂不可用，重试中...'); });
  }
  fetchStatus();
  setInterval(fetchStatus, 2000);

  // ---------- 硬件全通检测 ----------
  var btn = document.getElementById('btn-check');
  var dl = document.getElementById('btn-dl');
  var verdict = document.getElementById('verdict');
  var cnt = document.getElementById('cnt');
  var grp = document.getElementById('grp');
  var hint = document.getElementById('chk-hint');
  var timer = null;

  function showResult(r) {
    if (!r) return;
    verdict.style.display = 'block';
    verdict.textContent = r.verdict || '检测完成';
    var v = r.verdict || '';
    verdict.className = 'verdict ' + (v.indexOf('全通') === 0 ? 'ok' : (v.indexOf('异常较多') === 0 ? 'bad' : 'warn'));
    cnt.style.display = 'block';
    cnt.textContent = '通过 ' + r.pass + ' / 提示 ' + r.warn + ' / 异常 ' + r.fail +
      ' · 包版本 ' + (r.version || '-') + ' · 内核 ' + (r.kernel || '-');
    dl.style.display = 'inline-block';
    var html = '';
    var groups = r.groups || {};
    Object.keys(groups).forEach(function (g) {
      html += '<div class="grp" style="display:block"><h4>' + g + '</h4>';
      groups[g].forEach(function (it) {
        var st = (it.status || 'INFO').toUpperCase();
        html += '<div class="row"><span class="st ' + st + '">' + st + '</span>' +
          '<span>' + (it.name || '') + '</span> <span class="det">' + (it.detail || '') + '</span></div>';
      });
      html += '</div>';
    });
    grp.innerHTML = html;
    hint.style.display = 'none';
  }

  function poll() {
    fetch('api/hwcheck', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (s) {
        if (s.running) {
          btn.textContent = '检测中...';
          btn.disabled = true;
          hint.style.display = 'block';
          hint.textContent = '正在运行官方探针（VPU/NPU/编码），约 1 分钟，请勿关闭页面...';
          timer = setTimeout(poll, 2000);
          return;
        }
        if (s.done) {
          btn.textContent = '重新检测';
          btn.disabled = false;
          if (s.error) {
            verdict.style.display = 'block';
            verdict.className = 'verdict bad';
            verdict.textContent = '检测失败：' + s.error;
          } else {
            showResult(s.result);
          }
          timer = null;
        }
      })
      .catch(function () { timer = setTimeout(poll, 3000); });
  }

  btn.addEventListener('click', function () {
    btn.disabled = true;
    btn.textContent = '启动中...';
    fetch('api/hwcheck/run', { method: 'POST' })
      .then(function (r) { return r.json(); })
      .then(function (s) {
        if (s.started || s.reason === 'busy') { poll(); }
        else { btn.disabled = false; btn.textContent = '开始检测'; }
      })
      .catch(function () { btn.disabled = false; btn.textContent = '开始检测'; });
  });

  // 页面打开时若上次检测已完成，恢复显示
  poll_once();
  function poll_once() {
    fetch('api/hwcheck', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (s) {
        if (s.running) { poll(); return; }
        if (s.done && s.result) { showResult(s.result); }
      })
      .catch(function () {});
  }


  // ---------- GitHub Releases 更新提示（参照 AdGuard 的 ⟳） ----------
  (function () {
    var bar = document.getElementById('verbar');
    if (!bar) return;
    var cur = document.getElementById('cur-ver');
    var btn = document.getElementById('btn-update');
    var msg = document.getElementById('upd-msg');
    var box = document.getElementById('updbox');
    var title = document.getElementById('updtitle');
    var notes = document.getElementById('updnotes');
    var link = document.getElementById('updlink');

    function check(force) {
      msg.textContent = '检查中...';
      btn.disabled = true;
      fetch('api/update/check' + (force ? '?force=1' : ''), { cache: 'no-store' })
        .then(function (r) { return r.json(); })
        .then(function (d) {
          btn.disabled = false;
          cur.textContent = d.current || '-';
          if (d.error) { msg.textContent = '检查失败：' + d.error; return; }
          if (d.need_update) {
            msg.textContent = '发现新版本 ' + d.tag;
            title.textContent = '有新版本 ' + d.tag + '（当前 ' + d.current + '）';
            notes.textContent = d.notes || '';
            link.href = d.url || '#';
            box.style.display = 'block';
          } else {
            msg.textContent = d.latest ? '已是最新版本' : '暂时无法获取版本信息';
            box.style.display = 'none';
          }
        })
        .catch(function (e) {
          btn.disabled = false;
          msg.textContent = '检查失败：' + e;
        });
    }
    btn.addEventListener('click', function () { check(true); });
    check(false);
  })();
})();
