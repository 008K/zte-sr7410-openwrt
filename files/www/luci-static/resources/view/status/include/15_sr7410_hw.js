'use strict';
'require baseclass';
'require rpc';

const callSR7410Hw = rpc.declare({
	object: 'luci.sr7410-hw',
	method: 'status',
	expect: {}
});

function badge(text, color, bg) {
	return E('span', {
		'style': 'display:inline-block;padding:2px 8px;border-radius:10px;font-size:12px;font-weight:600;line-height:1.4;margin-right:6px;vertical-align:middle;color:' + color + ';background:' + bg + ';'
	}, text);
}

function formatBytes(b) {
	b = Number(b) || 0;
	if (b >= 1073741824)
		return (b / 1073741824).toFixed(2) + ' GiB';
	if (b >= 1048576)
		return (b / 1048576).toFixed(1) + ' MiB';
	if (b >= 1024)
		return (b / 1024).toFixed(1) + ' KiB';
	return b + ' B';
}

function renderTempBadge(tempStr) {
	if (!tempStr)
		return badge('N/A', '#666', 'rgba(128,128,128,0.15)');
	const t = parseFloat(tempStr);
	if (t >= 75)
		return badge(tempStr + ' °C（偏高）', '#fff', '#d9534f');
	if (t >= 60)
		return badge(tempStr + ' °C（温热）', '#fff', '#f0ad4e');
	return badge(tempStr + ' °C（正常）', '#fff', '#2e9e5b');
}

function renderRadioLine(tag, r) {
	if (!r || !r.up)
		return E('div', { 'style': 'margin:2px 0;opacity:0.75;' }, [
			badge(tag + ' 未启用', '#666', 'rgba(128,128,128,0.15)')
		]);
	const parts = [];
	if (r.channel)
		parts.push('信道 ' + r.channel + (r.freq_mhz ? ' (' + r.freq_mhz + ' MHz)' : ''));
	if (r.htmode || r.width)
		parts.push(r.htmode ? (r.htmode + (r.width ? ' / ' + r.width : '')) : r.width);
	if (r.txpower_dbm)
		parts.push('发射功率 ' + r.txpower_dbm + ' dBm');
	if (r.noise_dbm != null)
		parts.push('底噪 ' + r.noise_dbm + ' dBm');
	if (r.rxantenna)
		parts.push('RX链 0x' + parseInt(r.rxantenna, 10).toString(16));
	parts.push('在线 ' + (r.clients || 0) + ' 台');

	return E('div', { 'style': 'margin:3px 0;' }, [
		badge(tag, '#fff', tag === '5GHz' ? '#3b82f6' : '#0ea5e9'),
		E('span', {}, parts.join(' · '))
	]);
}

return baseclass.extend({
	title: '硬件芯片与流表加速状态',

	load: function() {
		return L.resolveDefault(callSR7410Hw(), {});
	},

	render: function(data) {
		if (!data || !data.cpu)
			return E('div', { 'class': 'alert-message warning' }, '未能获取 SR7410 硬件与加速状态。');

		const cpu = data.cpu || {};
		const wifi = data.wifi || {};
		const eth = data.ethernet || {};
		const npu = data.npu || {};
		const sw = data.sw_offload || {};

		// 1. CPU & Temperature
		const cpuNode = E('div', {}, [
			renderTempBadge(cpu.temp_c),
			E('span', { 'style': 'font-weight:500;' }, cpu.model || 'ZX279133'),
			E('div', { 'style': 'margin-top:3px;font-size:90%;opacity:0.85;' },
				'当前主频: ' + (cpu.cur_mhz ? (cpu.cur_mhz / 1000).toFixed(2) + ' GHz' : '?') +
				'（上限 ' + (cpu.max_mhz ? (cpu.max_mhz / 1000).toFixed(2) + ' GHz' : '?') +
				'） · 调速策略: ' + (cpu.governor || '?'))
		]);

		// 2. Wireless Chips
		const wifiNode = E('div', {}, [
			E('div', { 'style': 'font-weight:500;' },
				(wifi.chip || '2x Qualcomm QCN6224') + ' · 驱动 ' + (wifi.driver || 'ath12k_pci')),
			E('div', { 'style': 'margin:2px 0 4px;font-size:90%;opacity:0.85;' },
				'内存档位: ' + (wifi.mem_profile || '512M')),
			renderRadioLine('5GHz', wifi.radio5g),
			renderRadioLine('2.4GHz', wifi.radio2g)
		]);

		// 3. Wired Chips & Active Ports
		const upPorts = (eth.ports || []).filter(function(p) { return p.up; }).map(function(p) {
			const spd = p.speed >= 1000 ? ((p.speed / 1000) + ' Gbps') : (p.speed + ' Mbps');
			return p.label + ' [' + spd + (p.duplex ? ' ' + p.duplex : '') + ']';
		});
		const wanModeLabel = (eth.wan_proto || '').toUpperCase() + ' (' + (eth.wan_l3 || eth.wan_dev || 'wan') + ')';
		const ethNode = E('div', {}, [
			E('div', { 'style': 'font-weight:500;' }, eth.soc_mac || 'ZTE ZX279133'),
			E('div', { 'style': 'margin-top:2px;font-size:90%;opacity:0.85;' },
				'2.5G PHY: ' + (eth.phy_2p5g || 'RTL8221B-VB-CG') + ' · 千兆 PHY: ' + (eth.phy_1g || '4x GEPHY')),
			E('div', { 'style': 'margin-top:3px;font-size:90%;' }, [
				badge(eth.wan_up ? 'WAN 在线' : 'WAN 离线', '#fff', eth.wan_up ? '#2e9e5b' : '#888'),
				E('span', {}, '接入方式: ' + wanModeLabel + (upPorts.length ? ' · 已连接口: ' + upPorts.join('，') : ''))
			])
		]);

		// 4. NPU Hardware Offload
		let npuBadge;
		if (npu.state === 'active')
			npuBadge = badge('NPU 硬加速运行中', '#fff', '#2e9e5b');
		else if (npu.state === 'standby')
			npuBadge = badge('NPU 已开启待命', '#fff', '#3b82f6');
		else if (npu.state === 'bypassed')
			npuBadge = badge('NPU 硬件就绪 · 当前改走软加速', '#fff', '#0ea5e9');
		else if (npu.state === 'error')
			npuBadge = badge('NPU 异常', '#fff', '#d9534f');
		else
			npuBadge = badge('NPU 未开启', '#666', 'rgba(128,128,128,0.18)');

		const wanEngList = npu.wan_engines || [];
		const wanEngMode = wanEngList.length >= 2 ? ('双/多WAN: ' + wanEngList.join(' + ')) :
			(wanEngList.length === 1 ? ('单WAN: ' + wanEngList[0]) : '未分配');
		const npuNode = E('div', {}, [
			E('div', {}, [
				npuBadge,
				E('span', {}, npu.reason || '')
			]),
			E('div', { 'style': 'margin-top:3px;font-size:90%;opacity:0.85;' },
				'WAN 微码引擎: ' + wanEngMode +
				(npu.wan_pc ? (' (PC ' + npu.wan_pc + ')') : '') +
				' · 硬件状态: ' + (npu.prepared && !npu.fault ? 'ZX279133 PPU 正常就绪' : '异常')),
			E('div', { 'style': 'margin-top:2px;font-size:90%;opacity:0.85;' },
				'当前硬卸载流: ' + (npu.active_flows || 0) + ' 条' +
				(npu.pppoe_flows > 0 ? ('（PPPoE ' + npu.pppoe_flows + ' 条）') : '') +
				(npu.hw_bytes > 0 ? (' · 硬件累计: ' + formatBytes(npu.hw_bytes)) : '') +
				' · 历史统计: 成功 ' + (npu.tc_ok || 0) + ' / 拒绝 ' + (npu.tc_reject || 0))
		]);

		// 5. Software Flow Offload + BBR + RPS
		const swActive = !!sw.ft_active;
		const ratio = sw.total_flows > 0 ? Math.round((sw.offload_flows * 100) / sw.total_flows) : 0;
		const swBadge = swActive
			? badge('软件流表已生效', '#fff', '#2e9e5b')
			: badge('软件流表未开启', '#666', 'rgba(128,128,128,0.18)');

		const swNode = E('div', {}, [
			E('div', {}, [
				swBadge,
				E('span', {}, swActive
					? ('活跃加速连接: ' + (sw.offload_flows || 0) + ' / ' + (sw.total_flows || 0) + ' (' + ratio + '%) · 活跃流累计流量: ' + formatBytes(sw.offload_bytes))
					: '当前未检测到活动 nft flowtable ft')
			]),
			E('div', { 'style': 'margin-top:3px;font-size:90%;opacity:0.85;' },
				'加速覆盖接口: ' + (sw.ft_devices || '无') +
				(sw.wifi_covered ? '（有线 + WiFi + PPPoE 直连流量均生效）' : '')),
			E('div', { 'style': 'margin-top:2px;font-size:90%;opacity:0.85;' },
				'拥塞算法: ' + (sw.tcp_cca || 'cubic').toUpperCase() +
				' · 队列: ' + (sw.qdisc || 'fq_codel') +
				' · 多核分流: ' + (sw.rps_dualcore ? ('双核 RPS + RFS(' + (sw.rfs_cnt || 0) + ')') : '默认') +
				(sw.openclash_enabled ? (' · OpenClash 共存 (' + (sw.openclash_mode || 'active') + ')') : ''))
		]);

		const rows = [
			['CPU 芯片与温度', cpuNode],
			['无线芯片（Wi-Fi 7）', wifiNode],
			['有线芯片与网口', ethNode],
			['NPU 硬件加速', npuNode],
			['软件流表加速', swNode]
		];

		const table = E('table', { 'class': 'table' });
		for (let i = 0; i < rows.length; i++) {
			table.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '33%' }, [rows[i][0]]),
				E('td', { 'class': 'td left' }, [rows[i][1]])
			]));
		}
		return table;
	}
});
