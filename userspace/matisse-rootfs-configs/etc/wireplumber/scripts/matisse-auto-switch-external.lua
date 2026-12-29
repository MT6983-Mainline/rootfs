-- Matisse MT6983: 外部音频输出（蓝牙/USB）热插拔自动切换默认信宿
--
-- 背景：WirePlumber 的 default.configured.audio.sink 会以 30000+ 优先级
-- 压过蓝牙 A2DP (1010) / 有线耳机 (1009)，一旦历史状态写入内置扬声器，
-- 后续连接蓝牙耳机不会自动切流。本脚本实现：
--   1. 接入蓝牙/USB 音频输出时，自动更新 default.configured.audio.sink 并触发重扫；
--   2. 在外设连接期间若用户手动切回扬声器，本次连接尊重用户选择；
--   3. 断开该外设时自动清除指向它的 configured default，平滑回落到最佳可用设备。

log = Log.open_topic ("s-matisse-audio")

local external_sinks = {}

local function is_external_audio_sink (props, node_name)
  if props then
    if props ["bluez5.loopback"] == "true" or props ["api.bluez5.internal"] == "true" then
      return false
    end
    if props ["device.api"] == "bluez5" or
       props ["device.bus"] == "bluetooth" or
       props ["device.bus"] == "usb" then
      return true
    end
  end
  if node_name and (node_name:match ("^bluez_output%.") or node_name:match ("^alsa_output%.usb%-")) then
    return true
  end
  return false
end

local function parse_configured_name (metadata)
  local raw = metadata:find (0, "default.configured.audio.sink")
  if not raw then
    return nil
  end
  local ok, parsed = pcall (function ()
    return Json.Raw (raw):parse ()
  end)
  if ok and type (parsed) == "table" then
    return parsed ["name"]
  end
  return nil
end

SimpleEventHook {
  name = "matisse/auto-switch-external-added",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "session-item-added" },
      Constraint { "event.session-item.interface", "=", "linkable" },
      Constraint { "media.class", "c", "Audio/Sink", "Audio/Duplex" },
    },
  },
  execute = function (event)
    local source = event:get_source ()
    local si = event:get_subject ()
    if not si then
      return
    end
    local node = si:get_associated_proxy ("node")
    local props = (node and node.properties) or si.properties
    local node_name = (props and props ["node.name"]) or (si.properties and si.properties ["node.name"])
    if not node_name or not is_external_audio_sink (props, node_name) then
      return
    end

    external_sinks [node_name] = true

    local om = source:call ("get-object-manager", "metadata")
    local metadata = om and om:lookup { Constraint { "metadata.name", "=", "default" } } or nil
    if not metadata then
      return
    end

    metadata:set (0, "default.configured.audio.sink", nil, nil)
    metadata:set (0, "default.configured.audio.sink", "Spa:String:JSON",
        Json.Object { ["name"] = node_name }:to_string ())
    source:call ("schedule-rescan", "default-nodes")
    log:notice ("auto-switched default audio sink -> " .. node_name)
  end
}:register ()

SimpleEventHook {
  name = "matisse/auto-switch-external-removed",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "session-item-removed" },
      Constraint { "event.session-item.interface", "=", "linkable" },
      Constraint { "media.class", "c", "Audio/Sink", "Audio/Duplex" },
    },
  },
  execute = function (event)
    local source = event:get_source ()
    local si = event:get_subject ()
    local sprops = si and si.properties or nil
    local node_name = sprops and sprops ["node.name"] or nil
    if not node_name then
      return
    end
    -- 在 session-item-removed 回调中绝不访问已销毁 node 的 properties，避免 wp_properties_get(NULL) 断言
    local is_ext = external_sinks [node_name] or
                   node_name:match ("^bluez_output%.") or
                   node_name:match ("^alsa_output%.usb%-")
    external_sinks [node_name] = nil
    if not is_ext then
      return
    end

    local om = source:call ("get-object-manager", "metadata")
    local metadata = om and om:lookup { Constraint { "metadata.name", "=", "default" } } or nil
    if not metadata then
      return
    end

    local current = parse_configured_name (metadata)
    if current == node_name then
      metadata:set (0, "default.configured.audio.sink", nil, nil)
      source:call ("schedule-rescan", "default-nodes")
      log:notice ("cleared removed external default audio sink: " .. node_name)
    end
  end
}:register ()
