local m = Map("turboacc", "Turbo ACC 网络加速", "软件 Flow Offload / ZTE ZX279133 NPU 硬件加速 / BBR。ZTE NPU 硬件加速已通过双向数据完整性与并发控制面验收并支持开启；启用 QoS、SQM 或设备限速前应关闭流量卸载。BBR 只影响路由器自身 TCP。")
local s = m:section(NamedSection, "config", "turboacc")
s.anonymous = true
s.addremove = false

local e = s:option(Flag, "enabled", "应用本页设置")
e.default = "1"
e.rmempty = false

local sw = s:option(Flag, "sw_flow", "软件 Flow Offload")
sw.default = "1"
sw.rmempty = false

local hw = s:option(Flag, "hw_flow", "ZTE NPU 硬件加速 (Hardware Flow Offload)")
hw.description = "启用 ZX279133 原生 NPU 硬件流量卸载（已通过数据完整性与 SDT 9 并发验收）。"
hw:depends("sw_flow", "1")
hw.default = "1"
hw.rmempty = false

local bbr = s:option(Flag, "bbr_cca", "BBR TCP 拥塞控制")
bbr.default = "0"
bbr.rmempty = false

return m
