/*
 * SHIPAIS relay - 全球热点轮播
 *
 * VOC 单次只能查 10000 nm²（≈100×100 海里），物理上不可能一次拉全球。
 * 所以「全球都能看」靠两件事叠加：
 *   1) 用户拖到哪里，就按视野拉哪里（server.js 的 /ships）
 *   2) 中继在空闲时轮播全球主要航道/港口中心，把数据池慢慢铺满
 * 这样开机时全球档就有主要海域的船，用户探索过的海域也会留在缓存里。
 */
"use strict";

/** 全球主要航道与枢纽港（纬度、经度、名称） */
const HOTSPOTS = [
  // 中东 / 波斯湾（本项目初始视角所在，权重最高）
  { name: "霍尔木兹海峡", lat: 26.5, lon: 56.4, tier: 1 },
  { name: "杰贝阿里", lat: 25.0, lon: 55.1, tier: 1 },
  { name: "达曼", lat: 26.4, lon: 50.2, tier: 2 },
  { name: "阿布扎比", lat: 24.8, lon: 54.4, tier: 2 },
  { name: "亚丁湾", lat: 12.8, lon: 45.0, tier: 2 },
  { name: "红海中部", lat: 20.0, lon: 38.5, tier: 2 },
  { name: "苏伊士", lat: 30.0, lon: 32.5, tier: 1 },

  // 东亚
  { name: "新加坡", lat: 1.2, lon: 103.8, tier: 1 },
  { name: "马六甲", lat: 3.0, lon: 101.3, tier: 2 },
  { name: "上海", lat: 30.6, lon: 122.1, tier: 1 },
  { name: "宁波舟山", lat: 29.9, lon: 121.9, tier: 2 },
  { name: "深圳香港", lat: 22.4, lon: 114.0, tier: 1 },
  { name: "高雄", lat: 22.6, lon: 120.3, tier: 2 },
  { name: "釜山", lat: 35.1, lon: 129.1, tier: 1 },
  { name: "东京湾", lat: 35.3, lon: 139.8, tier: 2 },
  { name: "青岛", lat: 36.1, lon: 120.3, tier: 2 },
  { name: "天津", lat: 39.0, lon: 117.7, tier: 2 },
  { name: "胡志明", lat: 10.7, lon: 106.7, tier: 2 },
  { name: "雅加达", lat: -6.1, lon: 106.9, tier: 2 },

  // 南亚
  { name: "孟买", lat: 18.9, lon: 72.8, tier: 2 },
  { name: "科伦坡", lat: 6.9, lon: 79.8, tier: 2 },
  { name: "卡拉奇", lat: 24.8, lon: 67.0, tier: 2 },

  // 欧洲
  { name: "鹿特丹", lat: 51.9, lon: 4.3, tier: 1 },
  { name: "安特卫普", lat: 51.2, lon: 4.4, tier: 2 },
  { name: "汉堡", lat: 53.5, lon: 9.9, tier: 2 },
  { name: "英吉利海峡", lat: 50.0, lon: 1.0, tier: 1 },
  { name: "直布罗陀", lat: 36.0, lon: -5.3, tier: 1 },
  { name: "比雷埃夫斯", lat: 37.9, lon: 23.6, tier: 2 },
  { name: "伊斯坦布尔", lat: 41.0, lon: 29.0, tier: 2 },

  // 美洲
  { name: "洛杉矶长滩", lat: 33.7, lon: -118.2, tier: 1 },
  { name: "纽约", lat: 40.6, lon: -74.0, tier: 1 },
  { name: "休斯敦", lat: 29.5, lon: -95.0, tier: 2 },
  { name: "新奥尔良", lat: 29.9, lon: -90.1, tier: 2 },
  { name: "巴拿马运河", lat: 9.0, lon: -79.6, tier: 1 },
  { name: "温哥华", lat: 49.3, lon: -123.1, tier: 2 },
  { name: "桑托斯", lat: -24.0, lon: -46.3, tier: 2 },
  { name: "卡亚俄", lat: -12.1, lon: -77.1, tier: 2 },

  // 非洲 / 大洋洲
  { name: "好望角", lat: -34.0, lon: 18.4, tier: 2 },
  { name: "新加坡西锚地", lat: 1.5, lon: 102.5, tier: 2 },
  { name: "弗里曼特尔", lat: -32.0, lon: 115.7, tier: 2 },
  { name: "墨尔本", lat: -37.8, lon: 144.9, tier: 2 },
  { name: "悉尼", lat: -33.9, lon: 151.2, tier: 2 },
];

/** tier 1 每隔几轮扫一次（1 = 每轮都扫），tier 2 轮得更慢 */
function buildSchedule() {
  const t1 = HOTSPOTS.filter((h) => h.tier === 1);
  const t2 = HOTSPOTS.filter((h) => h.tier === 2);
  const seq = [];
  let i2 = 0;
  for (const h of t1) seq.push(h);
  // tier2 穿插：每扫完一轮 t1，插 2 个 t2
  let i1 = 0;
  for (const h of t1) {
    seq.push(h);
    for (let k = 0; k < 2 && i2 < t2.length; k++) seq.push(t2[i2++]);
    i1++;
  }
  while (i2 < t2.length) seq.push(t2[i2++]);
  void i1;
  return seq.length ? seq : t1;
}

module.exports = { HOTSPOTS, buildSchedule };
