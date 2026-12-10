// 竞品架构能力雷达图（主观评分，依据代码结构与扩展点数量，非性能实测）
(function () {
  var style = getComputedStyle(document.documentElement);
  var accent = style.getPropertyValue('--accent').trim();
  var accent2 = style.getPropertyValue('--accent2').trim();
  var muted = style.getPropertyValue('--muted').trim();
  var rule = style.getPropertyValue('--rule').trim();
  var ink = style.getPropertyValue('--ink').trim();
  var warn = style.getPropertyValue('--warn').trim();

  var el = document.getElementById('chart-capability-radar');
  if (!el || typeof echarts === 'undefined') {
    return;
  }

  var chart = echarts.init(el, null, { renderer: 'svg' });

  var indicators = [
    { name: '后端/协议\n可扩展性', max: 5 },
    { name: '存储与池化\n覆盖度', max: 5 },
    { name: '设备侧执行\n单元支持', max: 5 },
    { name: '元数据与\n弹性伸缩', max: 5 },
    { name: 'API/描述符\n完备性', max: 5 },
    { name: '可观测性', max: 5 },
    { name: '工程可\n维护性', max: 5 }
  ];

  var seriesData = [
    { name: 'hixl', value: [3, 2, 4, 2, 3, 3, 3] },
    { name: 'nixl', value: [5, 5, 4, 5, 5, 5, 3] },
    { name: 'asc-comm', value: [3, 1, 5, 1, 2, 3, 3] },
    { name: 'memfabric_hybrid', value: [4, 4, 4, 4, 3, 3, 2] },
    {
      name: 'UDK engine（设计目标）',
      value: [4, 5, 5, 4, 4, 4, 4],
      lineStyle: { width: 3, type: 'dashed' },
      areaStyle: { opacity: 0.14 }
    }
  ];

  chart.setOption({
    animation: false,
    color: [accent, accent2, muted, accent + '99', warn],
    tooltip: {
      trigger: 'item',
      appendToBody: true,
      backgroundColor: '#ffffff',
      borderColor: rule,
      textStyle: { color: ink, fontSize: 13 }
    },
    legend: {
      bottom: 0,
      textStyle: { color: muted, fontSize: 13 },
      itemWidth: 14,
      itemHeight: 8
    },
    radar: {
      center: ['50%', '46%'],
      radius: '62%',
      indicator: indicators,
      axisName: { color: ink, fontSize: 12, lineHeight: 16 },
      axisNameGap: 10,
      splitNumber: 5,
      splitLine: { lineStyle: { color: rule } },
      splitArea: { show: false },
      axisLine: { lineStyle: { color: rule } }
    },
    series: [{
      type: 'radar',
      symbolSize: 5,
      lineStyle: { width: 2 },
      areaStyle: { opacity: 0.08 },
      data: seriesData
    }]
  });

  window.addEventListener('resize', function () {
    chart.resize();
  });
})();
