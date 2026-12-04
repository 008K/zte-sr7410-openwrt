'use strict';
'require view';
'require rpc';
'require ui';

var callStatus = rpc.declare({
	object: 'luci.sr7410-system',
	method: 'status'
});

var callSwitchStock = rpc.declare({
	object: 'luci.sr7410-system',
	method: 'switch_stock'
});

return view.extend({
	load: function() {
		return callStatus();
	},

	handleSwitch: function() {
		ui.showModal(_('确认切回原厂系统'), [
			E('p', {}, _('此操作将擦除 B 槽启动校验头（b_header，128 KiB）并立即重启路由器，自动引导至原厂 A 槽系统。')),
			E('p', { 'style': 'color:#c94a4a;font-weight:bold;' }, _('注意：切回原厂系统后，若需再次切回 ImmortalWrt B 槽，需通过串口 U-Boot 写回 B 槽校验头。')),
			E('div', { 'class': 'right' }, [
				E('button', {
					'class': 'btn',
					'click': ui.hideModal
				}, _('取消')),
				' ',
				E('button', {
					'class': 'btn cbi-button-negative important',
					'click': function() {
						ui.hideModal();
						ui.showModal(_('正在切回原厂系统…'), [
							E('p', { 'class': 'spinning' }, _('正在擦除 b_header 并重启路由器，请等待约 60 秒…'))
						]);
						callSwitchStock().then(function(res) {
							if (!res || !res.ok) {
								ui.hideModal();
								ui.addNotification(null, E('p', {}, _('切换失败：') + ((res && res.error) ? res.error : _('未知错误'))), 'error');
							}
						}).catch(function(err) {
							ui.hideModal();
							ui.addNotification(null, E('p', {}, _('请求失败：') + err.message), 'error');
						});
					}
				}, _('确认切回原厂'))
			])
		]);
	},

	render: function(data) {
		var ready = data && data.ready;
		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('双系统切换 — 切回原厂 A 系统')),
			E('div', { 'class': 'cbi-section' }, [
				E('p', {}, _('中兴 SR7410 采用 A/B 双系统设计：原厂 A 槽（kernel1）全程只读保留；当前 B 槽运行 ImmortalWrt。')),
				E('p', {}, [
					E('strong', {}, _('当前切换就绪状态：')),
					E('span', {
						'style': ready ? 'color:#2b8a3e;font-weight:bold;' : 'color:#c94a4a;font-weight:bold;'
					}, ready ? _('就绪（b_header 128 KiB 可写）') : _('未就绪：') + (data && data.detail ? data.detail : _('未知')))
				]),
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'class': 'btn cbi-button-negative',
						'disabled': ready ? null : 'disabled',
						'click': ui.createHandlerFn(this, 'handleSwitch')
					}, _('切回原厂 A 系统'))
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
