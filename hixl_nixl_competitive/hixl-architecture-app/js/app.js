/**
 * ============================================================================
 * HIXL 软件架构图 —— 渲染与交互逻辑（D3.js v7）
 * ============================================================================
 * 职责划分：
 *   - js/data.js 提供数据（LAYERS / NODES / LINKS）
 *   - 本文件负责：分层布局、节点/连线绘制、缩放平移、悬停高亮、
 *                 层级筛选、组展开/折叠、节点详情面板、图例与技术栈聚合。
 *
 * 约定：NODES 中每个节点都带 `layer`（层 id），父节点由 CHILDREN 索引区分。
 * 扩展：新增节点/连线只改 data.js；新增交互在此文件注册。
 * ============================================================================
 */
"use strict";

/* ---------------------------------------------------------------------------
 * 0. 全局常量与状态
 * ------------------------------------------------------------------------- */
const GEO = {
  HX: 70,          // 画布左边界
  COL_W: 256,      // 列（层）宽
  H_GAP: 78,       // 列间距
  Y_START: 80,     // 层标题下方起始 y
  H_HEADER: 58,    // 顶层组卡片高度
  H_SUB: 44,       // 第二层起的组卡片高度
  H_CHILD: 40,     // 子卡片高度
  C_GAP: 14,       // 子卡片间距
  G_GAP: 30,       // 组与组间距
  Y_PAD: 44,       // 列底边距
  X_PAD: 60,       // 画布右边距
  LABEL_Y: 36      // 层标题 y
};

// 连线 kind 对应的颜色（描边 + 箭头）
const KIND_COLOR = { data: "#39d98a", control: "#66a8ff", type: "#a98bff" };
const KIND_NAME = { data: "数据面", control: "控制面", type: "类型/物理" };

// 可变状态
const state = {
  expanded: new Set(),     // 已展开的父节点 id
  hiddenLayers: new Set(), // 被隐藏的层 id
  selectedNode: null,
  selectedLink: null
};

// 派生索引
const NODE_MAP = {};
const LAYER_MAP = {};
const CHILDREN = {};       // parentId -> [child]
const ADJ = {};            // nodeId -> Set(邻接 nodeId)

// SVG 引用
let svgSel, zoomBehavior, containerG;
let svgW = 900, svgH = 600;
let contentW = 0, contentH = 0;

/* ---------------------------------------------------------------------------
 * 1. 数据索引
 * ------------------------------------------------------------------------- */
function buildIndex() {
  LAYERS.forEach((l) => { LAYER_MAP[l.id] = l; });
  NODES.forEach((n) => { NODE_MAP[n.id] = n; ADJ[n.id] = new Set(); });
  NODES.forEach((n) => {
    if (n.parent) (CHILDREN[n.parent] || (CHILDREN[n.parent] = [])).push(n);
  });
  LINKS.forEach((lk) => {
    ADJ[lk.source].add(lk.target);
    ADJ[lk.target].add(lk.source);
    if (!NODE_MAP[lk.source] || !NODE_MAP[lk.target]) {
      console.warn("连线引用了不存在的节点:", lk.id);
    }
  });
  // 预计算每个节点的嵌套深度（0 为顶层组）
  NODES.forEach((n) => {
    let d = 0, p = n.parent;
    while (p) { d++; p = NODE_MAP[p] ? NODE_MAP[p].parent : null; }
    n._depth = d;
  });
  // 默认展开规则：顶层组展开；接口(api)层的分类子组也默认展开，便于“全量展示 API 清单”。
  // 引擎等更深层子模块保持折叠，可逐级展开。
  Object.keys(CHILDREN).forEach((id) => {
    if (shouldExpandDefault(NODE_MAP[id])) state.expanded.add(id);
  });
}

function isExpandable(id) { return !!CHILDREN[id] && CHILDREN[id].length > 0; }

// 默认展开规则：顶层组(深度0) 展开；接口(api) 与 数据面(data) 的分类子组(深度1) 也展开。
function shouldExpandDefault(n) {
  const d = n._depth || 0;
  return d === 0 || ((n.layer === "api" || n.layer === "data") && d === 1);
}

// 节点当前是否可见：层开启 + 所有祖先均处于展开态
function isVisible(node) {
  const lyr = LAYER_MAP[node.layer];
  if (!lyr || state.hiddenLayers.has(lyr.id)) return false;
  let p = node.parent;
  while (p) {
    if (!state.expanded.has(p)) return false;   // 祖先被折叠则隐藏
    p = NODE_MAP[p] ? NODE_MAP[p].parent : null;
  }
  return true;
}

/* ---------------------------------------------------------------------------
 * 2. 布局：为每个“可见节点”计算几何矩形 {x0,y0,x1,y1,w,h}
 * ------------------------------------------------------------------------- */
const geom = {};

function rect(x0, y0, w, h) { return { x0, y0, x1: x0 + w, y1: y0 + h, w, h }; }

// 递归放置一个节点及其子孙：depth=0 为顶层组，越深卡片越小/越缩进。
// 返回新的 y 游标。非空组用 H_HEADER/H_SUB，叶子用 H_CHILD。
function placeNode(id, colX, cursor, depth) {
  const node = NODE_MAP[id];
  const kids = CHILDREN[id] || [];
  const hasKids = kids.length > 0;
  const w = depth === 0 ? GEO.COL_W : Math.max(120, GEO.COL_W - depth * 10);
  const x = depth === 0 ? colX : colX + (depth - 1) * 6; // 逐层缩进
  const h = hasKids ? (depth === 0 ? GEO.H_HEADER : GEO.H_SUB) : GEO.H_CHILD;

  geom[id] = rect(x, cursor, w, h);
  geom[id].depth = depth;
  cursor += h;

  if (hasKids && state.expanded.has(id)) {
    for (const k of kids) cursor = placeNode(k.id, colX, cursor, depth + 1); // 传 id，勿传节点对象
  }
  cursor += depth === 0 ? GEO.G_GAP : GEO.C_GAP; // 层级间距
  return cursor;
}

function computeLayout() {
  for (const k in geom) delete geom[k];

  const activeLayers = LAYERS.filter((l) => !state.hiddenLayers.has(l.id));
  const colInfo = activeLayers.map((layer, idx) => {
    const colX = GEO.HX + idx * (GEO.COL_W + GEO.H_GAP);
    const roots = NODES.filter((n) => !n.parent && n.layer === layer.id);
    let cursor = GEO.Y_START;
    roots.forEach((r) => { cursor = placeNode(r.id, colX, cursor, 0); });
    if (roots.length) cursor -= GEO.G_GAP; // 去掉末尾多余组间距
    const bottom = Math.max(GEO.Y_START, cursor) + GEO.Y_PAD;
    return { layer, colX, bottom };
  });

  contentW = (colInfo.length ? colInfo[colInfo.length - 1].colX + GEO.COL_W : 0) + GEO.X_PAD;
  contentH = colInfo.reduce((m, c) => Math.max(m, c.bottom), 40);
  return colInfo;
}

function anchor(id) {
  const g = geom[id];
  return g
    ? { x: g.x0 + g.w / 2, y: g.y0 + g.h / 2, g }
    : { x: 0, y: 0, g: null };
}

/* ---------------------------------------------------------------------------
 * 3. SVG 初始化 & 缩放
 * ------------------------------------------------------------------------- */
function initSvg() {
  svgSel = d3.select("#arch-svg");
  const box = document.querySelector(".svg-box");
  svgW = box.clientWidth || 900;
  svgH = box.clientHeight || 600;

  // 箭头 marker（每种 kind/颜色 + 双向需要 start）
  const defs = svgSel.append("defs");
  Object.keys(KIND_COLOR).forEach((k) => {
    ["end", "start"].forEach((pos) => {
      defs.append("marker")
        .attr("id", `arrow-${k}-${pos}`)
        .attr("viewBox", "0 0 12 12")
        .attr("refX", pos === "end" ? 10 : 2)
        .attr("refY", 6)
        .attr("markerWidth", 8).attr("markerHeight", 8)
        .attr("orient", "auto")
        .append("path")
        .attr("d", `M ${pos === "end" ? 1 : 0},1 L 10,6 L ${pos === "end" ? 1 : 0},11`)
        .attr("fill", KIND_COLOR[k]);
    });
  });

  containerG = svgSel.append("g").attr("class", "viewport");

  // 缩放行为（持引用以便按钮复用，保证 scaleExtent 生效）
  zoomBehavior = d3.zoom().scaleExtent([0.2, 5]).on("zoom", (ev) =>
    containerG.attr("transform", ev.transform)
  );
  svgSel.call(zoomBehavior);

  // 工具栏 / 导航
  document.getElementById("zoom-in").addEventListener("click", () => zoomBy(1.3));
  document.getElementById("zoom-out").addEventListener("click", () => zoomBy(1 / 1.3));
  document.getElementById("zoom-fit").addEventListener("click", fitView);
  document.getElementById("zoom-100").addEventListener("click", zoom100);
  document.getElementById("btn-reset").addEventListener("click", resetView);
  document.querySelectorAll(".nav-btn[data-scroll]").forEach((b) =>
    b.addEventListener("click", () =>
      document.getElementById(b.dataset.scroll).scrollIntoView({ behavior: "smooth", block: "start" })
    )
  );

  window.addEventListener("resize", () => {
    const nb = document.querySelector(".svg-box");
    svgW = nb.clientWidth || svgW;
    svgH = nb.clientHeight || svgH;
    fitView();
  });
}

function currentTransform() { return d3.zoomTransform(containerG.node()); }

// 以视口中心为原点缩放（保证中心点不漂移）
function zoomBy(factor) {
  const t = currentTransform();
  const c = [svgW / 2, svgH / 2];
  const ns = t.k * factor;
  const nx = c[0] - (c[0] - t.x) * (ns / t.k);
  const ny = c[1] - (c[1] - t.y) * (ns / t.k);
  applyTransform(d3.zoomIdentity.translate(nx, ny).scale(ns), 200);
}
function zoom100() { applyTransform(d3.zoomIdentity, 200); }
function fitView() {
  if (!contentW || !contentH) return;
  const scale = Math.min(svgW / contentW, svgH / contentH) * 0.94;
  const tx = Math.max(0, (svgW - contentW * scale) / 2);
  const ty = Math.max(0, (svgH - contentH * scale) / 2);
  applyTransform(d3.zoomIdentity.translate(tx, ty).scale(scale), 260);
}
function applyTransform(t, ms) {
  if (ms) zoomBehavior.transform(svgSel.transition().duration(ms), t);
  else zoomBehavior.transform(svgSel, t);
}
function resetView() {
  state.selectedNode = null;
  state.selectedLink = null;
  Object.keys(CHILDREN).forEach((id) => {
    if (shouldExpandDefault(NODE_MAP[id])) state.expanded.add(id);
    else state.expanded.delete(id);
  });
  clearSelectedClasses();
  draw();
  fitView();
}

/* ---------------------------------------------------------------------------
 * 4. 绘制
 * ------------------------------------------------------------------------- */
function draw() {
  containerG.selectAll("*").remove();
  const colInfo = computeLayout();

  // 可见节点/连线集合
  const visibleIds = new Set(NODES.filter((n) => isVisible(n)).map((n) => n.id));
  const visibleLinks = LINKS.filter(
    (lk) => visibleIds.has(lk.source) && visibleIds.has(lk.target)
  );

  // ---- 层背景块 + 标题 ----
  colInfo.forEach(({ layer, colX, bottom }) => {
    const bx = colX - 16, bw = GEO.COL_W + 32, by = 12, bh = Math.max(28, bottom - 12);
    const band = containerG.append("g").attr("class", "layer-band");
    band.append("rect").attr("class", "layer-block-bg")
      .attr("x", bx).attr("y", by).attr("width", bw).attr("height", bh).attr("rx", 10);
    band.append("rect").attr("class", "layer-block-border")
      .attr("x", bx).attr("y", by).attr("width", bw).attr("height", bh).attr("rx", 10);
    band.append("rect")
      .attr("x", bx).attr("y", by).attr("width", 4).attr("height", bh)
      .attr("rx", 2).attr("fill", layer.color);
    band.append("text").attr("class", "layer-label")
      .attr("x", colX + GEO.COL_W / 2).attr("y", GEO.LABEL_Y)
      .attr("text-anchor", "middle").text(layer.name);
  });

  // ---- 连线（先画，位于节点下层） ----
  visibleLinks.forEach((lk) => drawLinkEl(lk));

  // ---- 节点 ----
  visibleIds.forEach((id) => drawNodeEl(NODE_MAP[id]));

  // 重新绑定事件
  bindEvents();
}

/* ---- 单条连线 ---- */
function drawLinkEl(lk) {
  const a = anchor(lk.source), b = anchor(lk.target);
  if (!a.g || !b.g) return;
  const color = KIND_COLOR[lk.kind] || "#ccc";
  const dx = b.x - a.x;

  // 三次贝塞尔：跨列水平弯曲；同列垂直弯曲
  let d;
  if (Math.abs(dx) < 26) {
    const my = Math.min(a.y, b.y);
    d = `M${a.x} ${a.y} C${a.x} ${my - 70}, ${b.x} ${my - 70}, ${b.x} ${b.y}`;
  } else {
    const cpx = dx * 0.45;
    d = `M${a.x} ${a.y} C${a.x + cpx} ${a.y}, ${b.x - cpx} ${b.y}, ${b.x} ${b.y}`;
  }

  const g = containerG.append("g")
    .attr("class", "link").attr("data-kind", lk.kind).attr("data-lk", lk.id);

  g.append("path")
    .attr("class", "l-path")
    .attr("d", d).attr("fill", "none").attr("stroke", color)
    .attr("marker-end", `url(#arrow-${lk.kind}-end)`);
  if (lk.direction === "both") {
    g.select("path").attr("marker-start", `url(#arrow-${lk.kind}-start)`);
  }

  // 标签（居中，带底色）
  const mx = (a.x + b.x) / 2, my = (a.y + b.y) / 2;
  const label = lk.label || "";
  const tw = label.length * 6.6 + 14;
  g.append("rect").attr("class", "l-label-bg")
    .attr("x", mx - tw / 2).attr("y", my - 11).attr("width", tw).attr("height", 22).attr("rx", 5);
  g.append("text").attr("class", "l-label")
    .attr("x", mx).attr("y", my + 4).attr("text-anchor", "middle").text(label);

  return g;
}

/* ---- 单个节点卡片（支持多级嵌套：group 卡片 vs 叶子卡片）---- */
function drawNodeEl(n) {
  const r = geom[n.id];
  if (!r) return;
  const lyr = LAYER_MAP[n.layer];
  const color = lyr ? lyr.color : "#66a8ff";
  const depth = r.depth || 0;
  const hasKids = isExpandable(n.id);

  const wrap = containerG.append("g")
    .attr("class", "arch-node")
    .attr("data-node", n.id)
    .attr("cursor", "pointer");

  if (hasKids) {
    // ---- group 卡片：名称 +（可选副标题）+ 展开标记 + 层级标签 ----
    const header = depth === 0;
    wrap.append("rect")
      .attr("class", "node-rect parent")
      .attr("x", r.x0).attr("y", r.y0).attr("width", r.w).attr("height", r.h)
      .attr("rx", header ? 10 : 8)
      .attr("fill", color).attr("fill-opacity", header ? 0.16 : 0.1)
      .attr("stroke", color)
      .attr("stroke-opacity", header ? 1 : 0.7)
      .attr("stroke-dasharray", "6 3")
      .attr("stroke-width", header ? 2 : 1.4);

    const nameY = header ? r.y0 + 22 : r.y0 + r.h / 2 + 4;
    wrap.append("text").attr("class", "node-name")
      .attr("x", r.x0 + 14).attr("y", nameY)
      .attr("font-size", header ? 13 : 12)
      .text(trunc(n.name, header ? 20 : 17))
      .append("title").text(n.desc || n.name);

    if (header && n.tech && n.tech.length) {
      wrap.append("text").attr("class", "node-sub")
        .attr("x", r.x0 + 14).attr("y", r.y0 + 40).text(n.tech.join(" · "));
    }

    // 展开/折叠标记
    wrap.append("text").attr("class", "expand-ind")
      .attr("x", r.x1 - 18).attr("y", r.y0 + r.h / 2 + 6)
      .attr("text-anchor", "middle")
      .text(state.expanded.has(n.id) ? "−" : "+")
      .attr("font-size", "18");

    tag(wrap, r, lyr, lyr.short, header ? 8 : 14);
  } else {
    // ---- 叶子卡片：左名称 + 右技术标签 ----
    wrap.append("rect")
      .attr("class", "node-rect child")
      .attr("x", r.x0).attr("y", r.y0).attr("width", r.w).attr("height", r.h)
      .attr("rx", 8)
      .attr("fill", color).attr("fill-opacity", 0.08)
      .attr("stroke", color).attr("stroke-opacity", 0.55)
      .attr("stroke-width", 1.2);
    // 名称自适应：更深层卡片更窄，字号缩小并放宽截断，确保长 API 名完整可见
    const fs = depth >= 2 ? 10 : 11;
    const limit = Math.max(12, Math.floor((r.w - 48) / (depth >= 2 ? 5.2 : 6.0)));
    wrap.append("text").attr("class", "node-name")
      .attr("x", r.x0 + 12).attr("y", r.y0 + r.h / 2 + 4)
      .attr("font-size", fs).text(trunc(n.name, limit));
    if (n.tech && n.tech.length && depth < 2) tag(wrap, r, lyr, n.tech[0], 12); // 深层窄卡片不画标签，避免与长名称重叠
  }
}

/** 右上角小标签 */
function tag(wrap, r, lyr, text, topOffset) {
  text = trunc(text, 12); // 防止过长的技术标签溢出卡片
  const tw = text.length * 6 + 10, th = 16;
  const tx = r.x1 - tw - 8, ty = r.y0 + topOffset;
  wrap.append("rect")
    .attr("x", tx).attr("y", ty).attr("width", tw).attr("height", th).attr("rx", 8)
    .attr("fill", lyr.color).attr("fill-opacity", 0.28);
  wrap.append("text").attr("class", "node-tag")
    .attr("x", tx + tw / 2).attr("y", ty + th / 2 + 3).attr("text-anchor", "middle")
    .text(text);
}

function trunc(s, len) { return s.length > len ? s.slice(0, len - 1) + "…" : s; }

/* ---------------------------------------------------------------------------
 * 5. 交互：悬停高亮 / 点击详情 / 展开折叠 / 连线条目
 * ------------------------------------------------------------------------- */
function bindEvents() {
  const nodes = containerG.selectAll(".arch-node");
  nodes.on("mouseover", function () { highlight(this.getAttribute("data-node"), true); })
    .on("mouseout", function () { highlight(this.getAttribute("data-node"), false); })
    .on("click", function () { onNodeClick(this.getAttribute("data-node")); });

  containerG.selectAll(".link")
    .on("mouseover", function () { linkFocus(this, true); })
    .on("mouseout", function () { linkFocus(this, false); })
    .on("click", function () { selectLink(this.getAttribute("data-lk")); });
}

/** 节点悬停：仅对当前节点做轻微强调，不将其他组件变暗/隐藏 */
function highlight(id, on) {
  if (!on) { clearDim(); return; }
  containerG.selectAll(".arch-node").each(function () {
    d3.select(this).classed("hover", this.getAttribute("data-node") === id);
  });
}
function clearDim() {
  containerG.selectAll(".arch-node")
    .classed("hover", false).classed("connected", false).classed("dimmed", false);
  containerG.selectAll(".link").attr("opacity", 1);
}
function linkFocus(el, on) {
  containerG.selectAll(".link").attr("opacity", on ? 0.35 : 1).classed("active", false);
  if (on) { d3.select(el).attr("opacity", 1).classed("active", true); }
  else clearActiveSelections();
}
function clearActiveSelections() {
  containerG.selectAll(".link").classed("active", false).attr("opacity", 1);
}

function onNodeClick(id) {
  if (isExpandable(id)) {
    if (state.expanded.has(id)) state.expanded.delete(id);
    else state.expanded.add(id);
    // 展开/折叠时不重置缩放，保持当前视口位置以便看清嵌套内容
    state.selectedNode = null;
    state.selectedLink = null;
    draw();
    selectNode(id);
    return;
  }
  selectNode(id);
}

/** 清除画布上“选中”样式（node/link 高亮统一收口） */
function clearSelectedClasses() {
  containerG.selectAll(".link").attr("opacity", 1).classed("active", false);
  containerG.selectAll(".arch-node").classed("hover", false).classed("connected", false).classed("dimmed", false);
}

/* ---------------------------------------------------------------------------
 * 6. 详情面板
 * ------------------------------------------------------------------------- */
function selectNode(id) {
  state.selectedNode = id;
  state.selectedLink = null;
  clearSelectedClasses();
  renderDetail(nodeView(NODE_MAP[id]));
}

function selectLink(lkId) {
  const lk = LINKS.find((x) => x.id === lkId);
  if (!lk) return;
  state.selectedLink = lkId;
  state.selectedNode = null;
  clearSelectedClasses();
  containerG.select(`.link[data-lk="${lkId}"]`).attr("opacity", 1).classed("active", true);
  renderDetail({
    title: lk.label || "关联关系",
    badge: KIND_NAME[lk.kind] || lk.kind,
    badgeColor: KIND_COLOR[lk.kind],
    blocks: [
      { h: "方向", p: `${arrowText(lk.direction)}（${dirText(lk.direction)}）` },
      { h: "源节点", p: nodeName(lk.source) },
      { h: "目标节点", p: nodeName(lk.target) },
      { h: "说明", p: lk.kind === "data" ? "数据面传输路径" : lk.kind === "control" ? "控制/调用关系" : "类型/物理承载关系" }
    ]
  });
}

function nodeView(n) {
  const lyr = LAYER_MAP[n.layer];
  const inF = LINKS.filter((l) => l.target === n.id);
  const outF = LINKS.filter((l) => l.source === n.id);
  return {
    title: n.name,
    badge: lyr.name,
    badgeColor: lyr.color,
    blocks: [
      { h: "说明", p: n.desc || "—" },
      n.tech && n.tech.length ? { h: "技术栈", chips: n.tech } : null,
      inF.length ? { h: "流入关系", flows: inF.map((l) => ({ dir: "←", text: `${nodeName(l.source)}${l.label ? "：" + l.label : ""}` })) } : null,
      outF.length ? { h: "流出关系", flows: outF.map((l) => ({ dir: "→", text: `${nodeName(l.target)}${l.label ? "：" + l.label : ""}` })) } : null,
      isExpandable(n.id) ? { h: "包含子模块", chips: CHILDREN[n.id].map((c) => c.name) } : null
    ].filter(Boolean)
  };
}
function nodeName(id) { return NODE_MAP[id] ? NODE_MAP[id].name : id; }
function arrowText(d) { return d === "both" ? "⇅ 双向" : d === "up" ? "↑ 向上返回" : "↓ 向下调用"; }
function dirText(d) { return d === "both" ? "双向" : d === "up" ? "子→父（向上返回）" : "父→子（向下调用）"; }

function renderDetail(v) {
  const body = document.getElementById("detail-body");
  body.innerHTML = "";
  const h = document.createElement("h2");
  h.className = "detail-title";
  h.textContent = v.title;
  body.appendChild(h);
  const badge = document.createElement("span");
  badge.className = "detail-badge";
  badge.textContent = v.badge;
  badge.style.background = v.badgeColor || "#66a8ff";
  body.appendChild(badge);

  v.blocks.forEach((blk) => {
    const sec = document.createElement("div");
    sec.className = "detail-block";
    if (blk.h) { const s = document.createElement("h4"); s.textContent = blk.h; sec.appendChild(s); }
    if (blk.p) { const p = document.createElement("p"); p.textContent = blk.p; sec.appendChild(p); }
    if (blk.chips) {
      const c = document.createElement("div"); c.className = "chips";
      blk.chips.forEach((t) => {
        const span = document.createElement("span"); span.className = "chip"; span.textContent = t; c.appendChild(span);
      });
      sec.appendChild(c);
    }
    if (blk.flows) {
      const ul = document.createElement("ul"); ul.className = "flow-list";
      blk.flows.forEach((f) => {
        const li = document.createElement("li");
        const dir = document.createElement("span"); dir.className = "flow-dir"; dir.textContent = f.dir;
        const txt = document.createElement("span"); txt.textContent = f.text;
        li.appendChild(dir); li.appendChild(txt); ul.appendChild(li);
      });
      sec.appendChild(ul);
    }
    body.appendChild(sec);
  });
}

/* ---------------------------------------------------------------------------
 * 7. 筛选条 + 图例 + 技术栈面板
 * ------------------------------------------------------------------------- */
function toggleLayer(id) {
  if (state.hiddenLayers.has(id)) state.hiddenLayers.delete(id);
  else state.hiddenLayers.add(id);
  state.selectedNode = null;
  state.selectedLink = null;
  draw();
  syncFilterUI();
  const any = LAYERS.some((l) => !state.hiddenLayers.has(l.id));
  document.getElementById("empty-state").classList.toggle("hidden", any);
  if (any) fitView();
}

// 每个层按钮同步 ON/OFF 状态：切换样式、状态文字与 aria-pressed
function syncFilterUI() {
  document.querySelectorAll("#filter-bar .filter-chip").forEach((chip) => {
    const id = chip.dataset.layer;
    const on = !state.hiddenLayers.has(id);
    chip.classList.toggle("on", on);
    chip.classList.toggle("off", !on);
    chip.setAttribute("aria-pressed", on ? "true" : "false");
    const st = chip.querySelector(".st");
    if (st) {
      st.textContent = on ? "显示中" : "已隐藏";
      st.title = on ? "点击隐藏该层" : "点击显示该层";
    }
  });
  document.querySelectorAll("#legend-list li").forEach((li) => {
    const on = !state.hiddenLayers.has(li.dataset.layer);
    li.classList.toggle("off", !on);
    li.setAttribute("aria-pressed", on ? "true" : "false");
  });
}

function buildFilterUI() {
  const bar = document.getElementById("filter-bar");
  const legend = document.getElementById("legend-list");
  bar.innerHTML = "";
  legend.innerHTML = "";

  LAYERS.forEach((l) => {
    const count = NODES.filter((n) => n.layer === l.id).length;

    // ---- 层开关按钮（顶部筛选条）----
    const chip = document.createElement("button");
    chip.type = "button";
    chip.className = "filter-chip on";
    chip.dataset.layer = l.id;
    chip.setAttribute("role", "button");
    chip.setAttribute("aria-pressed", "true");
    chip.title = "点击隐藏该层";

    const dot = elT("span", "");
    dot.className = "dot";
    dot.style.background = l.color;

    const name = elT("span", `${l.short} · ${l.name}`);
    name.className = "name";

    const cnt = elT("span", `（${count}）`);
    cnt.className = "legend-desc";

    // 开关指示器（滑块滑块式）
    const sw = document.createElement("span");
    sw.className = "switch";
    sw.innerHTML = `<span class="knob"></span>`;

    // 状态文字（显示中 / 已隐藏）
    const st = elT("span", "显示中");
    st.className = "st";

    chip.appendChild(dot);
    chip.appendChild(name);
    chip.appendChild(cnt);
    chip.appendChild(sw);
    chip.appendChild(st);
    chip.addEventListener("click", () => toggleLayer(l.id));
    bar.appendChild(chip);

    // ---- 图例项（可点击联动筛选）----
    const li = document.createElement("li");
    li.dataset.layer = l.id;
    li.style.cursor = "pointer";
    li.setAttribute("role", "button");
    li.setAttribute("aria-pressed", "true");
    const dot2 = elT("span", "");
    dot2.className = "legend-dot";
    dot2.style.background = l.color;
    const nm = elT("span", l.name);
    nm.className = "name";
    const d = elT("span", `${count} 组件 · ${l.desc}`);
    d.className = "legend-desc";
    li.appendChild(dot2); li.appendChild(nm); li.appendChild(d);
    li.addEventListener("click", () => toggleLayer(l.id));
    legend.appendChild(li);
  });
}
function elT(t, txt) { const e = document.createElement(t); e.textContent = txt; return e; }

function buildTechPanel() {
  const list = document.getElementById("tech-list");
  const byLayer = {};
  NODES.forEach((n) => {
    const lyr = LAYER_MAP[n.layer];
    (n.tech || []).forEach((t) => {
      // 过滤路径/文件名式条目，保留关键字
      if (!/[/.]/.test(t)) (byLayer[lyr.name] || (byLayer[lyr.name] = new Set())).add(t);
    });
  });

  let html = "<h4>技术栈（按层聚合）</h4>";
  Object.keys(byLayer).forEach((ln) => {
    html += `<p class="dim" style="margin-top:10px">${ln}</p><div class="tech-chip-row">`;
    byLayer[ln].forEach((t) => { html += `<span class="chip">${esc(t)}</span>`; });
    html += "</div>";
  });
  html += `<h4>关键数据流</h4>
    <p>· <b>控制面</b>：TCP 握手（CtrlMsgPlugin）建链，交换 endpoint 与内存描述（GetRemoteMem 校验）。</p>
    <p>· <b>数据面</b>：RDMA / UB 通道传输；完成机制有 host_trans_flag（页对齐轮询）与 dev_trans_flag（设备 notify）双轨。</p>
    <p>· <b>协议栈</b>：UB-D2D → UBOE → UBG → RoCE-device → RoCE-host，由 EndpointMatcher 运行时按拓扑选择。</p>`;
  list.innerHTML = html;
}
function esc(s) { return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c])); }

/* ---------------------------------------------------------------------------
 * 8. 启动
 * ------------------------------------------------------------------------- */
function boot() {
  buildIndex();
  initSvg();
  buildFilterUI();
  buildTechPanel();
  syncFilterUI();
  draw();
  fitView();
  selectNode("hixleng"); // 引导：默认选中 HixlEngine（hixl_cs）
}

// 浏览器环境才自动启动（便于在 Node 中对纯布局函数做单元测试）
if (typeof document !== "undefined" && document.addEventListener) {
  document.addEventListener("DOMContentLoaded", boot);
}