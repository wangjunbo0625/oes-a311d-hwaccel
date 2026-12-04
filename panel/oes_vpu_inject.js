/* ===================== OES VPU 注入段（v5.9.27） =====================
   作用：1) GPU 卡片的占用环改成「左右对半」：左半圈 = GPU，右半圈 = VPU；
        2) 新增「VPU」页签（详细数据）。
   不再新增总览卡片（原生总览正好两行八格，多一张会把 NPU 挤出去）。
   数据：http://<host>:9099/api/status（IPv6 自动补方括号）。
   依赖：模块作用域内的 React(L)、jsx(R)、环形(Kn)。
   ==================================================================== */
var OesVpuBase = () => {
  // 浏览器对 IPv6 会给出 `[::1]`（自带方括号）或 `::1` 两种形态，统一先剥再补
  var h = (location.hostname || `127.0.0.1`).replace(/^\[/, ``).replace(/\]$/, ``);
  return h.indexOf(`:`) >= 0 ? `http://[` + h + `]:9099` : `http://` + h + `:9099`;
};
var OesVpuUseData = () => {
  var [e, t] = (0, L.useState)({ load: 0, fps: 0, active: !1, codec: ``, w: 0, h: 0, channels: 0 });
  (0, L.useEffect)(() => {
    var n = !0;
    var a = () => {
      fetch(OesVpuBase() + `/api/status`, { cache: `no-store` })
        .then(r => r.ok ? r.json() : Promise.reject())
        .then(d => d.vpu || d)
        .then(d => { n && d && typeof d.load === `number` && t(d) })
        .catch(() => {})
    };
    a();
    var i = setInterval(a, 2e3);
    return () => { n = !1, clearInterval(i) }
  }, []);
  return e
};
/* 半圈弧线：dir=-1 左半圈（顶→底，逆时针），dir=+1 右半圈（顶→底，顺时针） */
var OesHalfArc = ({ p: e, dir: n, color: t }) => {
  var q = Math.max(0, Math.min(100, Number(e) || 0)),
      cx = 34, cy = 34, r = 26,
      rad = a => a * Math.PI / 180,
      a0 = 270,
      a1 = n > 0 ? 270 + 1.8 * q : 270 - 1.8 * q,
      x0 = cx + r * Math.cos(rad(a0)), y0 = cy + r * Math.sin(rad(a0)),
      x1 = cx + r * Math.cos(rad(a1)), y1 = cy + r * Math.sin(rad(a1));
  if (q <= 0) return null;
  var large = q > 50 ? 1 : 0;
  return (0, R.jsx)(`path`, {
    d: `M ${x0.toFixed(2)} ${y0.toFixed(2)} A ${r} ${r} 0 ${large} ${n > 0 ? 1 : 0} ${x1.toFixed(2)} ${y1.toFixed(2)}`,
    fill: `none`, stroke: t, strokeWidth: 6, strokeLinecap: `round`
  })
};
var OesGpuVpuRing = ({ percent: e }) => {
  var d = OesVpuUseData(),
      g = Math.max(0, Math.min(100, Number(e) || 0)),
      v = Math.max(0, Math.min(100, Number(d && d.load) || 0)),
      C_GPU = `#3573f0`, C_VPU = `#12b5a5`, C_TRACK = `#e9ebef`;
  return (0, R.jsxs)(`svg`, {
    width: 68, height: 68, viewBox: `0 0 68 68`, style: { display: `block`, flex: `none` },
    children: [
      (0, R.jsx)(`title`, { children: `GPU ${Math.round(g)}% / VPU ${Math.round(v)}%` }),
      (0, R.jsx)(`path`, { d: `M 34 8 A 26 26 0 0 0 34 60`, fill: `none`, stroke: C_TRACK, strokeWidth: 6, strokeLinecap: `round` }),
      (0, R.jsx)(`path`, { d: `M 34 8 A 26 26 0 0 1 34 60`, fill: `none`, stroke: C_TRACK, strokeWidth: 6, strokeLinecap: `round` }),
      (0, R.jsx)(OesHalfArc, { p: g, dir: -1, color: C_GPU }),
      (0, R.jsx)(OesHalfArc, { p: v, dir: 1, color: C_VPU }),
      (0, R.jsx)(`text`, { x: 34, y: 32, textAnchor: `middle`, fontSize: 11, fontWeight: 700, fill: C_GPU, children: `${Math.round(g)}` }),
      (0, R.jsx)(`text`, { x: 34, y: 46, textAnchor: `middle`, fontSize: 11, fontWeight: 700, fill: C_VPU, children: `${Math.round(v)}` })
    ]
  })
};
var OesVpuRow = ({ k: e, v: t }) => (0, R.jsxs)(`div`, {
  style: {
    display: `flex`, alignItems: `center`, justifyContent: `space-between`,
    padding: `12px 0`, fontSize: 14,
    borderBottom: `1px solid var(--semi-color-border,#e9ebef)`
  },
  children: [
    (0, R.jsx)(`span`, { style: { color: `var(--semi-color-text-2,#8a9199)` }, children: e }),
    (0, R.jsx)(`span`, { style: { fontWeight: 600, color: `var(--semi-color-text-0,#1a1a1a)` }, children: t })
  ]
});
var OesVpuTab = () => {
  var e = OesVpuUseData(),
      act = !!(e && e.active),
      pct = (e && e.load) || 0;
  return (0, R.jsxs)(`div`, { style: { display: `flex`, flexDirection: `column`, gap: 16, paddingBottom: 24 }, children: [
    (0, R.jsxs)(`div`, {
      style: {
        display: `flex`, alignItems: `center`, gap: 32, borderRadius: 16,
        border: `1px solid var(--semi-usage-border-color-border,#e9ebef)`,
        background: `var(--semi-color-bg-2,#fff)`, padding: `28px 32px`
      },
      children: [
        (0, R.jsx)(`div`, { style: { flex: `none`, width: 132, height: 132 }, children: (0, R.jsx)(Kn, { percent: pct }) }),
        (0, R.jsxs)(`div`, { style: { display: `flex`, flexDirection: `column`, flex: 1, minWidth: 0 }, children: [
          (0, R.jsx)(`div`, { style: { fontSize: 18, fontWeight: 600, marginBottom: 8, color: `var(--semi-color-text-0,#1a1a1a)` }, children: `VPU 硬解占用` }),
          (0, R.jsx)(OesVpuRow, { k: `编码格式`, v: act ? (e.codec || ``).toUpperCase() : `-` }),
          (0, R.jsx)(OesVpuRow, { k: `分辨率`, v: act ? `${e.w} × ${e.h}` : `-` }),
          (0, R.jsx)(OesVpuRow, { k: `实测帧率`, v: `${(e && e.fps) || 0} fps` }),
          (0, R.jsx)(OesVpuRow, { k: `解码通道`, v: `${(e && e.channels) || 0}` })
        ] })
      ]
    }),
    (0, R.jsx)(`div`, {
      style: { fontSize: 12, color: `var(--semi-color-text-2,#8a9199)` },
      children: `占用 = 实测解码帧率 ÷ 该分辨率下硬件峰值帧率；数据取自 /sys/class/vdec 实时帧计数。`
    })
  ] })
};
