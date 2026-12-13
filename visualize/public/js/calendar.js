const SVG_NS = 'http://www.w3.org/2000/svg';

function createSvgElement(tag, attrs) {
  const el = document.createElementNS(SVG_NS, tag);
  if (attrs) {
    Object.keys(attrs).forEach((key) => {
      el.setAttribute(key, String(attrs[key]));
    });
  }
  return el;
}

function computeNiceMax(rawMax) {
  const value = Math.max(1, Number(rawMax) || 1);
  const exponent = Math.floor(Math.log10(value));
  const fraction = value / Math.pow(10, exponent);
  let niceFraction = 10;
  if (fraction <= 1) niceFraction = 1;
  else if (fraction <= 2) niceFraction = 2;
  else if (fraction <= 5) niceFraction = 5;
  return niceFraction * Math.pow(10, exponent);
}

function formatAxisNumber(value) {
  const n = Number(value) || 0;
  if (n >= 1000000) {
    return (n / 1000000).toFixed(n % 1000000 === 0 ? 0 : 1) + 'M';
  }
  if (n >= 1000) {
    return (n / 1000).toFixed(n % 1000 === 0 ? 0 : 1) + 'k';
  }
  return String(Math.round(n));
}

const CalendarHeatmap = {
  container: null,
  brushContainer: null,
  summaryElement: null,
  calendarTooltip: null,
  trendTooltip: null,
  data: [],
  trendRange: { start: null, end: null },
  cellSize: 14,
  cellPadding: 3,
  lightColors: ['#edf1f4', '#bce8b6', '#73cf76', '#36a952', '#167b38'],
  darkColors: ['#202838', '#1f4d36', '#267848', '#33a65c', '#48d378'],
  onDateSelected: null,
  onRangeSelected: null,
  brushState: null,

  init() {
    this.container = document.getElementById('calendar-heatmap');
    this.brushContainer = document.getElementById('date-brush');
    this.summaryElement = document.getElementById('calendar-summary');
    if (!this.container || !this.brushContainer) {
      console.error('日期可视化容器未找到');
    }
  },

  ensureTooltip(propName, className) {
    if (!this[propName]) {
      const tip = document.createElement('div');
      tip.className = 'tooltip ' + className;
      tip.style.display = 'none';
      document.body.appendChild(tip);
      this[propName] = tip;
    }
    return this[propName];
  },

  showTooltip(tip, html, pageX, pageY) {
    if (!tip) return;
    tip.innerHTML = html;
    tip.style.display = 'block';
    tip.style.left = (pageX + 10) + 'px';
    tip.style.top = (pageY - 10) + 'px';
  },

  hideTooltip(tip) {
    if (tip) tip.style.display = 'none';
  },

  getPalette() {
    return document.body.dataset.theme === 'dark' ? this.darkColors : this.lightColors;
  },

  async load() {
    try {
      const rows = await ApiCache.fetchJson('/api/daily-stats');
      this.data = Array.isArray(rows) ? rows.map((row) => ({
        date: row.date,
        count: Math.max(0, Number(row.count) || 0)
      })) : [];
      this.renderCalendar();
      if (this.trendRange.start && this.trendRange.end) this.renderTrend();
      return this.data;
    } catch (error) {
      console.error('加载每日统计失败:', error);
      this.data = [];
      this.showError('每日统计加载失败: ' + error.message);
      return this.data;
    }
  },

  setTrendRange(start, end) {
    this.trendRange = { start, end };
    this.renderTrend();
  },

  getRangeRows(start, end) {
    if (!start || !end) return [];
    const counts = new Map(this.data.map((row) => [row.date, row.count]));
    return DateUtils.eachDay(start, end).map((date) => {
      const value = DateUtils.format(date);
      return { date: value, count: counts.get(value) || 0 };
    });
  },

  getAnnualRange() {
    const endDate = DateUtils.todayLocal();
    const startDate = DateUtils.previousYearSameDay(endDate);
    return { start: DateUtils.format(startDate), end: DateUtils.format(endDate) };
  },

  renderCalendar() {
    if (!this.container) return;
    const { start, end } = this.getAnnualRange();
    const rows = this.getRangeRows(start, end);
    const dataMap = new Map(rows.map((row) => [row.date, row.count]));
    const rangeStart = DateUtils.parse(start);
    const rangeEnd = DateUtils.parse(end);
    const startDate = DateUtils.addDays(rangeStart, -rangeStart.getUTCDay());
    const endDate = DateUtils.addDays(rangeEnd, 6 - rangeEnd.getUTCDay());
    const allDates = [];
    for (let date = startDate; date <= endDate; date = DateUtils.addDays(date, 1)) {
      allDates.push(new Date(date.getTime()));
    }

    this.container.innerHTML = '';
    const tooltip = this.ensureTooltip('calendarTooltip', 'calendar-tooltip');
    this.hideTooltip(tooltip);

    const step = this.cellSize + this.cellPadding;
    const weeks = Math.floor((endDate - startDate) / 604800000) + 1;
    const width = Math.max(weeks * step + 68, 260);
    const height = 7 * step + 38;
    const maxCount = Math.max(...rows.map((row) => row.count), 1);
    const style = getComputedStyle(document.body);
    const panelColor = style.getPropertyValue('--panel').trim() || '#fff';
    const textColor = style.getPropertyValue('--text').trim() || '#172033';
    const palette = this.getPalette();
    const getColor = (count) => count <= 0
      ? palette[0]
      : palette[Math.min(4, Math.max(1, Math.ceil((count / maxCount) * 4)))];

    const svg = createSvgElement('svg', {
      width,
      height,
      'data-window-start': start,
      'data-window-end': end
    });

    allDates.forEach((date) => {
      const value = DateUtils.format(date);
      const outOfWindow = value < start || value > end;
      const weekIdx = Math.floor((date - startDate) / 604800000);
      const count = dataMap.get(value) || 0;
      const rect = createSvgElement('rect', {
        class: 'day',
        width: this.cellSize,
        height: this.cellSize,
        x: weekIdx * step + 46,
        y: date.getUTCDay() * step + 25,
        fill: outOfWindow ? 'transparent' : getColor(count),
        'data-date': value,
        stroke: panelColor,
        'stroke-width': 1,
        rx: 2
      });
      rect.style.pointerEvents = outOfWindow ? 'none' : 'auto';

      if (!outOfWindow) {
        rect.addEventListener('pointerenter', (event) => {
          this.showTooltip(
            tooltip,
            '<strong>' + value + ' · ' + DateUtils.weekday(date) + '</strong><br>按键数：' + DateUtils.formatNumber(count),
            event.pageX,
            event.pageY
          );
          rect.setAttribute('stroke', textColor);
          rect.setAttribute('stroke-width', '2');
        });
        rect.addEventListener('pointermove', (event) => {
          tooltip.style.left = (event.pageX + 10) + 'px';
          tooltip.style.top = (event.pageY - 10) + 'px';
        });
        rect.addEventListener('pointerleave', () => {
          this.hideTooltip(tooltip);
          rect.setAttribute('stroke', panelColor);
          rect.setAttribute('stroke-width', '1');
        });
        rect.addEventListener('click', () => {
          if (this.onDateSelected) this.onDateSelected(value);
        });
      }
      svg.appendChild(rect);
    });

    ['日', '一', '二', '三', '四', '五', '六'].forEach((label, index) => {
      const text = createSvgElement('text', {
        class: 'day-label',
        x: 33,
        y: index * step + 25 + this.cellSize / 2,
        dy: '.35em',
        'text-anchor': 'end'
      });
      text.textContent = label;
      svg.appendChild(text);
    });

    let lastMonth = '';
    allDates.forEach((date) => {
      const monthKey = date.getUTCFullYear() + '-' + String(date.getUTCMonth() + 1).padStart(2, '0');
      if (monthKey === lastMonth || date.getUTCDate() > 7) return;
      lastMonth = monthKey;
      const week = Math.floor((date - startDate) / 604800000);
      const text = createSvgElement('text', {
        class: 'month-label',
        x: week * step + 46,
        y: 12
      });
      text.textContent = monthKey;
      svg.appendChild(text);
    });

    this.container.appendChild(svg);

    const total = rows.reduce((sum, row) => sum + row.count, 0);
    const active = rows.filter((row) => row.count > 0).length;
    this.setSummary('近一年 · ' + start + ' 至 ' + end + ' · ' + active + ' 个活跃日 · ' + DateUtils.formatNumber(total) + ' 次按键');
  },

  renderTrend() {
    if (!this.brushContainer) return;
    const { start, end } = this.trendRange;
    if (!start || !end) {
      this.brushContainer.innerHTML = '<p class="empty-cell">暂无可用日期范围</p>';
      this.brushState = null;
      this.setTrendSummary([]);
      return;
    }

    const rows = this.getRangeRows(start, end);
    this.brushContainer.innerHTML = '';
    const tooltip = this.ensureTooltip('trendTooltip', 'trend-tooltip');
    this.hideTooltip(tooltip);

    if (!rows.length) {
      this.brushContainer.innerHTML = '<p class="empty-cell">暂无可用日期范围</p>';
      this.brushState = null;
      this.setTrendSummary([]);
      return;
    }

    const width = Math.max(this.brushContainer.clientWidth || 780, 560);
    const height = 180;
    const margin = { top: 13, right: 12, bottom: 30, left: 42 };
    const plotLeft = margin.left;
    const plotRight = width - margin.right;
    const plotTop = margin.top;
    const plotBottom = height - margin.bottom;
    const plotWidth = plotRight - plotLeft;
    const plotHeight = plotBottom - plotTop;

    const rawMax = Math.max(...rows.map((row) => row.count), 1);
    const yMax = computeNiceMax(rawMax);
    const yOf = (count) => plotBottom - (Math.min(yMax, Math.max(0, count)) / yMax) * plotHeight;
    const barStep = plotWidth / rows.length;

    const svg = createSvgElement('svg', {
      width,
      height,
      viewBox: '0 0 ' + width + ' ' + height
    });

    // Y 轴虚线网格与刻度
    const gridGroup = createSvgElement('g', { class: 'trend-grid' });
    const yTicks = 3;
    for (let i = 0; i <= yTicks; ++i) {
      const value = (yMax / yTicks) * i;
      const y = yOf(value);
      gridGroup.appendChild(createSvgElement('line', {
        x1: plotLeft,
        x2: plotRight,
        y1: y,
        y2: y
      }));
      const label = createSvgElement('text', {
        x: plotLeft - 6,
        y: y,
        dy: '.32em',
        'text-anchor': 'end'
      });
      label.textContent = formatAxisNumber(value);
      gridGroup.appendChild(label);
    }
    svg.appendChild(gridGroup);

    // X 轴基线与日期刻度
    const axisGroup = createSvgElement('g', { class: 'axis' });
    axisGroup.appendChild(createSvgElement('line', {
      x1: plotLeft,
      x2: plotRight,
      y1: plotBottom,
      y2: plotBottom
    }));
    const xTickCount = Math.min(7, rows.length);
    const tickStride = Math.max(1, Math.ceil(rows.length / xTickCount));
    for (let idx = 0; idx < rows.length; idx += tickStride) {
      const cx = plotLeft + (idx + 0.5) * barStep;
      axisGroup.appendChild(createSvgElement('line', {
        x1: cx,
        x2: cx,
        y1: plotBottom,
        y2: plotBottom + 5
      }));
      const label = createSvgElement('text', {
        x: cx,
        y: plotBottom + 18,
        'text-anchor': 'middle'
      });
      label.textContent = rows[idx].date.slice(5);
      axisGroup.appendChild(label);
    }
    svg.appendChild(axisGroup);

    // 每日柱状条
    const barsGroup = createSvgElement('g', { class: 'trend-bars' });
    const barElements = rows.map((row, idx) => {
      const x = plotLeft + idx * barStep + 1;
      const w = Math.max(2, barStep - 2);
      const y = yOf(row.count);
      const h = Math.max(row.count > 0 ? 2 : 0, plotBottom - y);
      const rect = createSvgElement('rect', {
        class: 'trend-bar',
        'data-date': row.date,
        x,
        y: plotBottom - h,
        width: w,
        height: h,
        rx: 2
      });
      barsGroup.appendChild(rect);
      return rect;
    });
    svg.appendChild(barsGroup);

    // 原生 SVG 水平区间刷选器（Pointer Events）
    const brushGroup = createSvgElement('g', { class: 'brush' });
    const overlay = createSvgElement('rect', {
      class: 'overlay',
      x: plotLeft,
      y: plotTop,
      width: plotWidth,
      height: plotHeight
    });
    const selectionRect = createSvgElement('rect', {
      class: 'selection',
      x: plotLeft,
      y: plotTop,
      width: plotWidth,
      height: plotHeight,
      rx: 2
    });
    const westHandle = createSvgElement('rect', {
      class: 'handle handle--w',
      x: plotLeft - 3,
      y: plotTop + 4,
      width: 6,
      height: Math.max(8, plotHeight - 8),
      rx: 2
    });
    const eastHandle = createSvgElement('rect', {
      class: 'handle handle--e',
      x: plotRight - 3,
      y: plotTop + 4,
      width: 6,
      height: Math.max(8, plotHeight - 8),
      rx: 2
    });
    brushGroup.appendChild(overlay);
    brushGroup.appendChild(selectionRect);
    brushGroup.appendChild(westHandle);
    brushGroup.appendChild(eastHandle);
    svg.appendChild(brushGroup);

    this.brushState = {
      rows,
      width,
      plotLeft,
      plotRight,
      plotTop,
      plotBottom,
      plotWidth,
      barStep,
      selectionRect,
      westHandle,
      eastHandle,
      x0: plotLeft,
      x1: plotRight,
      hoveredIndex: -1
    };

    const toSvgPoint = (event) => {
      const bounds = svg.getBoundingClientRect();
      const scaleX = bounds.width > 0 ? width / bounds.width : 1;
      const scaleY = bounds.height > 0 ? height / bounds.height : 1;
      return {
        x: (event.clientX - bounds.left) * scaleX,
        y: (event.clientY - bounds.top) * scaleY
      };
    };

    const setHoveredBar = (index) => {
      if (!this.brushState || this.brushState.hoveredIndex === index) return;
      if (this.brushState.hoveredIndex >= 0 && barElements[this.brushState.hoveredIndex]) {
        barElements[this.brushState.hoveredIndex].classList.remove('is-hovered');
      }
      this.brushState.hoveredIndex = index;
      if (index >= 0 && barElements[index]) {
        barElements[index].classList.add('is-hovered');
      }
    };

    let drag = null;

    svg.addEventListener('pointermove', (event) => {
      const pt = toSvgPoint(event);
      if (drag && drag.pointerId === event.pointerId) {
        const clampedX = Math.max(plotLeft, Math.min(plotRight, pt.x));
        drag.currentX = clampedX;
        drag.moved = drag.moved || Math.abs(clampedX - drag.downX) >= 4;
        if (drag.mode !== 'create' || drag.moved) {
          this.updateBrushVisuals(
            Math.min(drag.anchorX, clampedX),
            Math.max(drag.anchorX, clampedX)
          );
        }
      }

      if (pt.x >= plotLeft && pt.x <= plotRight && pt.y >= plotTop && pt.y <= plotBottom) {
        const idx = Math.max(0, Math.min(rows.length - 1, Math.floor((pt.x - plotLeft) / barStep)));
        setHoveredBar(idx);
        const row = rows[idx];
        this.showTooltip(
          tooltip,
          '<strong>' + row.date + '</strong><br>按键数：' + DateUtils.formatNumber(row.count),
          event.pageX,
          event.pageY
        );
      } else {
        setHoveredBar(-1);
        this.hideTooltip(tooltip);
      }
    });

    svg.addEventListener('pointerleave', () => {
      setHoveredBar(-1);
      this.hideTooltip(tooltip);
    });

    brushGroup.addEventListener('pointerdown', (event) => {
      if (event.button !== undefined && event.button !== 0) return;
      if (!this.brushState) return;
      event.preventDefault();
      const pt = toSvgPoint(event);
      const clampedX = Math.max(plotLeft, Math.min(plotRight, pt.x));

      let mode = 'create';
      let anchorX = clampedX;
      if (event.target === westHandle) {
        mode = 'resize-w';
        anchorX = this.brushState.x1;
      } else if (event.target === eastHandle) {
        mode = 'resize-e';
        anchorX = this.brushState.x0;
      }

      drag = {
        pointerId: event.pointerId,
        mode,
        downX: clampedX,
        currentX: clampedX,
        anchorX,
        prevX0: this.brushState.x0,
        prevX1: this.brushState.x1,
        moved: false
      };

      if (svg.setPointerCapture) {
        try { svg.setPointerCapture(event.pointerId); } catch (_) {}
      }
    });

    const finishDrag = (event, cancelled) => {
      if (!drag || drag.pointerId !== event.pointerId) return;
      const finished = drag;
      drag = null;
      if (svg.releasePointerCapture) {
        try { svg.releasePointerCapture(event.pointerId); } catch (_) {}
      }

      if (cancelled || !this.brushState) {
        if (this.brushState) this.updateBrushVisuals(finished.prevX0, finished.prevX1);
        return;
      }

      if (finished.mode === 'create' && !finished.moved) {
        this.updateBrushVisuals(finished.prevX0, finished.prevX1);
        const clickedIdx = Math.max(
          0,
          Math.min(rows.length - 1, Math.floor((finished.downX - plotLeft) / barStep))
        );
        if (this.onDateSelected) {
          this.onDateSelected(rows[clickedIdx].date);
        }
        return;
      }

      const selStart = Math.min(finished.anchorX, finished.currentX);
      const selEnd = Math.max(finished.anchorX, finished.currentX);
      const startIdx = Math.max(
        0,
        Math.min(rows.length - 1, Math.floor((selStart - plotLeft) / barStep))
      );
      const endIdx = Math.max(
        startIdx,
        Math.min(rows.length - 1, Math.floor((Math.max(selStart, selEnd - 1) - plotLeft) / barStep))
      );

      this.updateBrushVisuals(
        plotLeft + startIdx * barStep,
        plotLeft + (endIdx + 1) * barStep
      );

      if (this.onRangeSelected) {
        this.onRangeSelected({
          start: rows[startIdx].date,
          end: rows[endIdx].date
        });
      }
    };

    svg.addEventListener('pointerup', (event) => finishDrag(event, false));
    svg.addEventListener('pointercancel', (event) => finishDrag(event, true));

    this.brushContainer.appendChild(svg);
    this.setBrushRange(start, end);
    this.setTrendSummary(rows);
  },

  updateBrushVisuals(x0, x1) {
    if (!this.brushState) return;
    const left = Math.max(this.brushState.plotLeft, Math.min(this.brushState.plotRight, Math.min(x0, x1)));
    const right = Math.max(left, Math.min(this.brushState.plotRight, Math.max(x0, x1)));
    this.brushState.x0 = left;
    this.brushState.x1 = right;
    this.brushState.selectionRect.setAttribute('x', String(left));
    this.brushState.selectionRect.setAttribute('width', String(Math.max(1, right - left)));
    this.brushState.westHandle.setAttribute('x', String(left - 3));
    this.brushState.eastHandle.setAttribute('x', String(right - 3));
  },

  setBrushRange(start, end) {
    if (!this.brushState || !start || !end) return;
    const { rows, plotLeft, barStep } = this.brushState;
    if (!rows.length) return;

    let startIdx = rows.findIndex((r) => r.date >= start);
    if (startIdx < 0) startIdx = 0;
    let endIdx = -1;
    for (let i = rows.length - 1; i >= 0; --i) {
      if (rows[i].date <= end) {
        endIdx = i;
        break;
      }
    }
    if (endIdx < startIdx) endIdx = startIdx;

    this.updateBrushVisuals(
      plotLeft + startIdx * barStep,
      plotLeft + (endIdx + 1) * barStep
    );
  },

  setTrendSummary(rows) {
    const total = rows.reduce((sum, row) => sum + row.count, 0);
    const peak = rows.reduce((max, row) => Math.max(max, row.count), 0);
    const totalElement = document.getElementById('trend-total');
    const peakElement = document.getElementById('trend-peak');
    if (totalElement) totalElement.textContent = DateUtils.formatNumber(total);
    if (peakElement) peakElement.textContent = DateUtils.formatNumber(peak);
  },

  setSummary(message) {
    if (this.summaryElement) this.summaryElement.textContent = message;
  },

  showError(message) {
    if (this.container) this.container.innerHTML = '<p class="empty-cell">' + message + '</p>';
    if (this.brushContainer) this.brushContainer.innerHTML = '<p class="empty-cell">' + message + '</p>';
  },

  setDateSelectHandler(handler) { this.onDateSelected = handler; },
  setRangeSelectHandler(handler) { this.onRangeSelected = handler; }
};

window.CalendarHeatmap = CalendarHeatmap;
