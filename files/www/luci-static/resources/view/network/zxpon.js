'use strict';
'require view';
'require form';

return view.extend({
	render: function() {
		var m, s, o;

		m = new form.Map('pon', 'GPON 注册配置',
			'预存 GPON 认证信息到本机 /etc/config/pon（兼容 pbs05/ponwrt）。平时只需填写「基础设置」里的几项，其余保持默认即可。' +
			'当前光发射安全锁强制关闭，保存不会解锁激光发射；待 Stage 3C/3D 完成后在「网络 → 接口」中建 PPPoE 绑定 pon0.<宽带VLAN> 即可拨号。');

		/* Section 1: line0 (xpon) */
		s = m.section(form.NamedSection, 'line0', 'xpon', '线路参数');
		s.addremove = false;
		s.tab('basic', '基础设置');
		s.tab('advanced', '高级选项（一般不用改）');

		o = s.taboption('basic', form.Value, 'serial_number', 'GPON 序列号 (SN)',
			'光猫背面标签或原厂配置中的 12 位（4 位字母 + 8 位十六进制）或 16 位十六进制 SN。');
		o.placeholder = '例如 ABCD12345678';
		o.rmempty = true;
		o.validate = function(section_id, value) {
			if (!value)
				return true;
			if (/^[A-Za-z]{4}[0-9A-Fa-f]{8}$/.test(value) || /^[0-9A-Fa-f]{16}$/.test(value))
				return true;
			return '请输入 12 位（4 位字母 + 8 位十六进制）或 16 位十六进制 SN';
		};

		o = s.taboption('basic', form.Value, 'internet_vlan', '宽带业务 VLAN ID',
			'后续 Stage 3D/3E 宽带 PPPoE 接口 pon0.<VLAN> 使用（1–4094）。');
		o.datatype = 'range(1,4094)';
		o.placeholder = '如 41';
		o.rmempty = true;

		o = s.taboption('basic', form.Value, 'iptv_vlan', 'IPTV VLAN ID（可选）',
			'仅作备忘，后续在「网络 → 接口」为 pon0.<IPTV_VLAN> 建桥接或 IPoE/PPPoE 接口使用。');
		o.datatype = 'range(1,4094)';
		o.placeholder = '不用 IPTV 可留空';
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'device', 'PON 网络设备');
		o.default = 'pon0';
		o.readonly = true;

		o = s.taboption('advanced', form.ListValue, 'mode', 'PON 模式');
		o.value('gpon', 'GPON（F673AV9a 硬件仅支持 GPON）');
		o.default = 'gpon';
		o.readonly = true;

		o = s.taboption('advanced', form.Value, 'registration_id', 'Registration ID / PLOAM 密码',
			'仅少数地区 OLT 使用，通常留空；不超过 36 个字符。');
		o.password = true;
		o.rmempty = true;
		o.validate = function(section_id, value) {
			if (!value || value.length <= 36)
				return true;
			return '长度不能超过 36 个字符';
		};

		/* Section 2: line0_omci (omci) */
		s = m.section(form.NamedSection, 'line0_omci', 'omci', '认证身份（LOID / OMCI）');
		s.addremove = false;
		s.tab('basic', '基础设置');
		s.tab('advanced', '高级选项（一般不用改）');

		o = s.taboption('basic', form.Value, 'loid', 'LOID（宽带识别码）',
			'国内三大运营商常见注册码；从原厂光猫页面或本地配置获取，仅存本机。');
		o.rmempty = true;

		o = s.taboption('basic', form.Value, 'loid_password', 'LOID 密码（可选）');
		o.password = true;
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'device', 'OMCI 裸帧接口');
		o.default = 'omci0';
		o.readonly = true;

		o = s.taboption('advanced', form.ListValue, 'omcc_version', 'OMCC 协议版本');
		o.value('0xb0', '0xb0（G.988，推荐）');
		o.value('0x86', '0x86（旧版 G.984.4）');
		o.default = '0xb0';

		o = s.taboption('advanced', form.Flag, 'disable_enhanced_security', '禁用增强安全模式（OMCI MSK）');
		o.default = '0';

		o = s.taboption('advanced', form.Value, 'alloc_id_timeout', 'Alloc-ID 等待超时（秒）',
			'0 表示不超时。');
		o.datatype = 'uinteger';
		o.default = '30';

		o = s.taboption('advanced', form.Value, 'operator_id', '运营商标识 (Operator ID)');
		o.value('CMCC', 'CMCC（中国移动）');
		o.value('CTC', 'CTC（中国电信）');
		o.value('CU', 'CU（中国联通）');
		o.default = 'CMCC';
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'vendor_id', 'Vendor ID（4 字符）');
		o.rmempty = true;
		o.validate = function(section_id, value) {
			if (!value || value.length === 4)
				return true;
			return 'Vendor ID 必须为 4 个字符';
		};

		o = s.taboption('advanced', form.Value, 'equipment_id', 'Equipment ID');
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'hardware_version', '硬件版本');
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'software_version', '软件版本');
		o.rmempty = true;

		return m.render();
	}
});
