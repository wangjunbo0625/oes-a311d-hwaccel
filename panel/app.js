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
    txt('foot', 'GPU ' + (d.gpu_mhz ? d.gpu_mhz + 'MHz' : '-') + ' · VPU ' + (v.active ? '硬解中' : '空闲') + ' · 每 2 秒刷新');
  }

  function fetchStatus() {
    fetch('/api/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(render)
      .catch(function () { txt('foot', '数据暂不可用，重试中...'); });
  }

  fetchStatus();
  setInterval(fetchStatus, 2000);
})();
