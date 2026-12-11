(function () {
  var style = getComputedStyle(document.documentElement);
  var accent = style.getPropertyValue('--accent').trim();
  var accent2 = style.getPropertyValue('--accent2').trim();
  var ink = style.getPropertyValue('--ink').trim();
  var muted = style.getPropertyValue('--muted').trim();
  var rule = style.getPropertyValue('--rule').trim();

  var categories = [
    '传输入口',
    '设备与上下文',
    '原生适配层',
    '端点与握手',
    '内存/缓冲区',
    '切片与任务',
    '提交/完成线程',
    '流控与监控',
    '参数'
  ];
  var rdma = [1328, 1264, 214, 2140, 382, 223, 2468, 2413, 193];
  var ub = [877, 373, 1777, 900, 699, 636, 1462, 910, 207];

  var el = document.getElementById('chart-loc');
  if (!el || typeof echarts === 'undefined') return;

  var chart = echarts.init(el, null, { renderer: 'svg' });
  chart.setOption({
    animation: false,
    tooltip: {
      trigger: 'axis',
      axisPointer: { type: 'shadow' },
      appendToBody: true,
      valueFormatter: function (v) { return v + ' 行'; }
    },
    legend: {
      data: ['rdma', 'ub'],
      top: 0,
      textStyle: { color: muted, fontSize: 12 }
    },
    grid: { left: 130, right: 24, top: 36, bottom: 28 },
    xAxis: {
      type: 'value',
      name: '代码行数（含 .h/.cpp）',
      nameLocation: 'end',
      nameGap: 8,
      nameTextStyle: { color: muted, fontSize: 11 },
      axisLabel: { color: muted, fontSize: 11 },
      axisLine: { lineStyle: { color: rule } },
      splitLine: { lineStyle: { color: rule } }
    },
    yAxis: {
      type: 'category',
      data: categories,
      axisLabel: { color: ink, fontSize: 12 },
      axisLine: { lineStyle: { color: rule } },
      axisTick: { show: false }
    },
    series: [
      {
        name: 'rdma',
        type: 'bar',
        data: rdma,
        barMaxWidth: 14,
        itemStyle: { color: accent }
      },
      {
        name: 'ub',
        type: 'bar',
        data: ub,
        barMaxWidth: 14,
        itemStyle: { color: accent2 }
      }
    ]
  });

  window.addEventListener('resize', function () { chart.resize(); });
})();
