/* ApexLOB Interactive Quant Terminal — Safe DOM Renderer (Zero innerHTML) */
(() => {
  "use strict";

  const $ = (id) => document.getElementById(id);
  const el = (tag, cls, txt) => {
    const n = document.createElement(tag);
    if (cls) n.className = cls;
    if (txt !== undefined && txt !== null) n.textContent = String(txt);
    return n;
  };

  let theme = localStorage.getItem("apex_theme") || "dark";
  function applyTheme(t) {
    theme = t === "light" ? "light" : "dark";
    document.documentElement.setAttribute("data-theme", theme);
    localStorage.setItem("apex_theme", theme);
    $("btn-theme").textContent = theme === "dark" ? "Light Mode" : "Dark Mode";
  }

  function showToast(msg) {
    const t = $("toast");
    t.textContent = msg;
    t.classList.remove("hidden");
    clearTimeout(showToast._tm);
    showToast._tm = setTimeout(() => t.classList.add("hidden"), 2800);
  }

  async function apiPost(url, body) {
    const resp = await fetch(url, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body || {}),
    });
    const data = await resp.json().catch(() => ({}));
    if (!resp.ok) throw new Error(data.error || `HTTP ${resp.status}`);
    return data;
  }

  function renderDualChart(container, seriesA, seriesB, unitPrefix) {
    container.replaceChildren();
    if (!seriesA || seriesA.length < 2 || !seriesB || seriesB.length < 2) {
      container.appendChild(el("p", "muted small", "Run simulation to render curves."));
      return;
    }
    const all = [...seriesA, ...seriesB];
    const minV = Math.min(...all, 0);
    const maxV = Math.max(...all, 0);
    const pad = maxV === minV ? 1 : (maxV - minV) * 0.1;
    const lo = minV - pad;
    const hi = maxV + pad;

    const W = 540, H = 175, mL = 54, mR = 12, mT = 12, mB = 22;
    const pW = W - mL - mR, pH = H - mT - mB;
    const ns = "http://www.w3.org/2000/svg";
    const svg = document.createElementNS(ns, "svg");
    svg.setAttribute("viewBox", `0 0 ${W} ${H}`);
    svg.setAttribute("class", "chart-svg");

    const mapY = (v) => mT + pH * (1 - (v - lo) / (hi - lo));

    [0, 0.5, 1].forEach((f) => {
      const y = mT + pH * f;
      const v = hi - (hi - lo) * f;
      const line = document.createElementNS(ns, "line");
      line.setAttribute("x1", String(mL));
      line.setAttribute("x2", String(W - mR));
      line.setAttribute("y1", y.toFixed(1));
      line.setAttribute("y2", y.toFixed(1));
      line.setAttribute("class", "chart-grid");
      svg.appendChild(line);

      const lbl = document.createElementNS(ns, "text");
      lbl.setAttribute("x", "4");
      lbl.setAttribute("y", (y + 4).toFixed(1));
      lbl.setAttribute("class", "chart-label");
      lbl.textContent = `${unitPrefix}${Math.round(v)}`;
      svg.appendChild(lbl);
    });

    if (lo < 0 && hi > 0) {
      const zY = mapY(0);
      const zl = document.createElementNS(ns, "line");
      zl.setAttribute("x1", String(mL));
      zl.setAttribute("x2", String(W - mR));
      zl.setAttribute("y1", zY.toFixed(1));
      zl.setAttribute("y2", zY.toFixed(1));
      zl.setAttribute("class", "chart-zero");
      svg.appendChild(zl);
    }

    const toPath = (arr) =>
      arr
        .map((v, i) => {
          const x = mL + (pW * i) / (arr.length - 1);
          const y = mapY(v);
          return `${i === 0 ? "M" : "L"}${x.toFixed(1)},${y.toFixed(1)}`;
        })
        .join(" ");

    const pB = document.createElementNS(ns, "path");
    pB.setAttribute("d", toPath(seriesB));
    pB.setAttribute("class", "line-b");
    svg.appendChild(pB);

    const pA = document.createElementNS(ns, "path");
    pA.setAttribute("d", toPath(seriesA));
    pA.setAttribute("class", "line-a");
    svg.appendChild(pA);

    container.appendChild(svg);
  }

  function renderMM(res) {
    $("sim-timing").textContent = `C++20 Sim: ${res.elapsed_ms} ms (${res.params.steps} steps)`;
    const tbody = $("mm-tbody");
    tbody.replaceChildren();
    [
      ["Avellaneda-Stoikov (Inventory Skew)", res.avellaneda_stoikov],
      ["Naive Symmetric MM (Baseline)", res.naive_symmetric],
    ].forEach(([label, r]) => {
      const tr = el("tr");
      tr.appendChild(el("td", "", label));
      const pnlTd = el("td", `num ${r.final_pnl_usd >= 0 ? "pos" : "neg"}`, `${r.final_pnl_usd >= 0 ? "+" : ""}$${r.final_pnl_usd.toFixed(2)}`);
      tr.appendChild(pnlTd);
      tr.appendChild(el("td", "num", r.sharpe.toFixed(2)));
      tr.appendChild(el("td", "num", `$${r.max_drawdown_usd.toFixed(2)}`));
      tr.appendChild(el("td", "num", `${r.max_abs_inventory} sh`));
      tr.appendChild(el("td", "num", r.inventory_rms.toFixed(1)));
      tr.appendChild(el("td", "num", r.fill_count));
      tr.appendChild(el("td", `num ${r.avg_5step_markout_ticks >= 0 ? "pos" : "neg"}`, `${r.avg_5step_markout_ticks >= 0 ? "+" : ""}${r.avg_5step_markout_ticks.toFixed(2)}`));
      tbody.appendChild(tr);
    });

    renderDualChart($("chart-pnl"), res.avellaneda_stoikov.pnl_series, res.naive_symmetric.pnl_series, "$");
    renderDualChart($("chart-inv"), res.avellaneda_stoikov.inv_series, res.naive_symmetric.inv_series, "");
  }

  function renderBook(snap) {
    const s = snap.stats;
    $("ob-bid").textContent = s.best_bid > 0 ? `$${s.best_bid.toFixed(2)}` : "EMPTY";
    $("ob-ask").textContent = s.best_ask > 0 ? `$${s.best_ask.toFixed(2)}` : "EMPTY";
    $("ob-spread").textContent = `$${s.spread_usd.toFixed(2)} / $${s.mid.toFixed(2)}`;
    $("ob-obi").textContent = `${(s.obi * 100).toFixed(1)}%`;
    $("ob-counts").textContent = `Active: ${s.active_orders} | Fills: ${s.total_fills} | Vol: ${s.total_volume}`;

    const maxQty = Math.max(1, ...snap.bids.map((b) => b.qty), ...snap.asks.map((a) => a.qty));

    const bWrap = $("bids-ladder");
    bWrap.replaceChildren();
    snap.bids.forEach((b) => {
      const row = el("div", "ladder-row");
      const bar = el("div", "depth-bar depth-bid");
      bar.style.width = `${Math.round((b.qty / maxQty) * 100)}%`;
      row.appendChild(bar);
      row.appendChild(el("span", "pos", `$${b.price.toFixed(2)}`));
      row.appendChild(el("span", "", `${b.qty} (${b.orders})`));
      bWrap.appendChild(row);
    });

    const aWrap = $("asks-ladder");
    aWrap.replaceChildren();
    snap.asks.forEach((a) => {
      const row = el("div", "ladder-row");
      const bar = el("div", "depth-bar depth-ask");
      bar.style.width = `${Math.round((a.qty / maxQty) * 100)}%`;
      row.appendChild(bar);
      row.appendChild(el("span", "neg", `$${a.price.toFixed(2)}`));
      row.appendChild(el("span", "", `${a.qty} (${a.orders})`));
      aWrap.appendChild(row);
    });

    const tape = $("trade-tape");
    tape.replaceChildren();
    if (!snap.tape || snap.tape.length === 0) {
      tape.appendChild(el("div", "mini-row muted", "No fills yet — submit an aggressive LIMIT/MARKET/IOC order!"));
    } else {
      snap.tape.forEach((f) => {
        const row = el("div", "mini-row");
        row.appendChild(el("span", f.aggressor === "BUY" ? "pos" : "neg", `#${f.seq_no} ${f.aggressor} ${f.qty} @ $${f.price.toFixed(2)}`));
        row.appendChild(el("span", "muted", `M:${f.maker_id} / T:${f.taker_id}`));
        tape.appendChild(row);
      });
    }
  }

  async function runMMSim() {
    const btn = $("btn-run-mm");
    btn.disabled = true;
    $("global-error").classList.add("hidden");
    try {
      const res = await apiPost("/api/simulate-mm", {
        gamma: parseFloat($("mm-gamma").value),
        sigma_ticks: parseFloat($("mm-sigma").value),
        toxic_prob: parseFloat($("mm-toxic").value),
        steps: parseInt($("mm-steps").value, 10),
        seed: parseInt($("mm-seed").value, 10),
      });
      renderMM(res);
    } catch (err) {
      $("global-error").textContent = err.message;
      $("global-error").classList.remove("hidden");
    } finally {
      btn.disabled = false;
    }
  }

  async function runExecSim() {
    const btn = $("btn-run-exec");
    btn.disabled = true;
    $("exec-error").classList.add("hidden");
    try {
      const res = await apiPost("/api/simulate-exec", {
        parent_qty: parseInt($("ex-qty").value, 10),
        twap_slices: parseInt($("ex-slices").value, 10),
      });
      const box = $("exec-result");
      box.replaceChildren();
      box.appendChild(el("div", "", `Parent BUY ${res.parent_qty} sh | Arrival Mid: $${res.arrival_price_usd.toFixed(2)}`));
      box.appendChild(el("div", "neg", `Market Sweep : Avg $${res.market_sweep.avg_fill_price_usd.toFixed(4)} | Shortfall: +${res.market_sweep.implementation_shortfall_bps.toFixed(2)} bps`));
      box.appendChild(el("div", "pos", `TWAP (${res.twap_slices} slices): Avg $${res.twap.avg_fill_price_usd.toFixed(4)} | Shortfall: ${res.twap.implementation_shortfall_bps >= 0 ? "+" : ""}${res.twap.implementation_shortfall_bps.toFixed(2)} bps`));
      box.appendChild(el("strong", "pos", `Slippage Saved by TWAP: ${res.bps_saved_by_twap >= 0 ? "+" : ""}${res.bps_saved_by_twap.toFixed(2)} bps`));
    } catch (err) {
      $("exec-error").textContent = err.message;
      $("exec-error").classList.remove("hidden");
    } finally {
      btn.disabled = false;
    }
  }

  async function loadBook() {
    try {
      const resp = await fetch("/api/book", { cache: "no-store" });
      if (resp.ok) renderBook(await resp.json());
    } catch (err) {
      $("order-error").textContent = err.message;
      $("order-error").classList.remove("hidden");
    }
  }

  document.addEventListener("DOMContentLoaded", () => {
    applyTheme(theme);
    $("btn-theme").addEventListener("click", () => applyTheme(theme === "dark" ? "light" : "dark"));

    const tabs = document.querySelectorAll(".tab");
    const panels = document.querySelectorAll(".tab-panel");
    tabs.forEach((tab) => {
      tab.addEventListener("click", () => {
        const tgt = tab.dataset.tab;
        tabs.forEach((t) => {
          const active = t === tab;
          t.classList.toggle("active", active);
          t.setAttribute("aria-selected", active ? "true" : "false");
        });
        panels.forEach((p) => {
          const match = p.id === `panel-${tgt}`;
          p.classList.toggle("active", match);
          p.hidden = !match;
        });
      });
    });

    $("form-mm").addEventListener("submit", (e) => { e.preventDefault(); runMMSim(); });
    $("form-exec").addEventListener("submit", (e) => { e.preventDefault(); runExecSim(); });

    $("form-order").addEventListener("submit", async (e) => {
      e.preventDefault();
      $("order-error").classList.add("hidden");
      const btn = $("btn-submit-order");
      btn.disabled = true;
      try {
        const otype = $("o-type").value;
        const payload = {
          side: $("o-side").value,
          order_type: otype,
          qty: Number($("o-qty").value),
        };
        if (otype !== "MARKET") payload.price = Number($("o-price").value);
        const snap = await apiPost("/api/book/order", payload);
        renderBook(snap);
        const lr = snap.last_result;
        const box = $("last-order-result");
        box.textContent = `Order #${lr.order_id} -> ${lr.status} | Filled: ${lr.filled_qty} | Rem: ${lr.remaining_qty} | AvgPx: $${lr.avg_fill_price.toFixed(4)}`;
        box.classList.remove("hidden");
      } catch (err) {
        $("order-error").textContent = err.message;
        $("order-error").classList.remove("hidden");
      } finally {
        btn.disabled = false;
      }
    });

    $("form-cancel").addEventListener("submit", async (e) => {
      e.preventDefault();
      $("order-error").classList.add("hidden");
      try {
        const snap = await apiPost("/api/book/cancel", { order_id: parseInt($("c-oid").value, 10) });
        renderBook(snap);
        showToast(snap.cancel_ok ? `Cancelled order #${snap.cancelled_order_id} in O(1).` : `Order #${snap.cancelled_order_id} not found.`);
      } catch (err) {
        $("order-error").textContent = err.message;
        $("order-error").classList.remove("hidden");
      }
    });

    $("btn-reset-book").addEventListener("click", async () => {
      try {
        const snap = await apiPost("/api/book/reset", {});
        renderBook(snap);
        showToast("Reset L2 order book to $100.00.");
      } catch (err) {
        $("order-error").textContent = err.message;
        $("order-error").classList.remove("hidden");
      }
    });

    runMMSim();
    loadBook();
    runExecSim();
  });
})();
