import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components.esp32 import include_builtin_idf_component
from esphome.const import CONF_ID

CONF_SCREENSHOT_PORT = "screenshot_port"

weather_station_ns = cg.esphome_ns.namespace("weather_station")
WeatherStation = weather_station_ns.class_("WeatherStation", cg.Component)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(WeatherStation),
        cv.Required("panel_width"): cv.int_,
        cv.Required("panel_height"): cv.int_,
        # HTTP screenshot server port (ws_screenshot.h); unset = disabled
        cv.Optional(CONF_SCREENSHOT_PORT): cv.port,
    }
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    # ESP-IDF builtin components are excluded from builds by default in
    # 2026.x; ws_screenshot.cpp includes esp_http_server.h, so re-include it
    # (same as web_server_idf / esp32_camera_web_server)
    include_builtin_idf_component("esp_http_server")
    cg.add(var.set_panel_size(config["panel_width"], config["panel_height"]))
    if (port := config.get(CONF_SCREENSHOT_PORT)) is not None:
        cg.add(var.set_screenshot_port(port))
