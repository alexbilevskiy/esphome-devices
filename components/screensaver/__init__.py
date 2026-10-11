"""Display-agnostic screensaver: self-playing demos (Langton's ant, pong,
brick breaker, tetris) drawn through the standard display writer interface.

Attach it to any display by calling `draw()` from the display's writer
lambda; the field spans the whole display minus the configured offset, and
the games adapt to its size. The optional select/number entities live inside
the component (mode + step pace); both are restored across reboots.
"""

import esphome.codegen as cg
from esphome.components import number, select
import esphome.config_validation as cv
from esphome.const import (
    CONF_ID,
    CONF_MODE,
    CONF_NUMBER,
    CONF_OFFSET_X,
    CONF_OFFSET_Y,
)
from esphome.types import ConfigType

DEPENDENCIES = ["display"]
# The component creates select/number entities; without this the entities
# generate fine but the select/number C++ sources never make it into the
# build (entity_includes.h then fails on the missing headers).
AUTO_LOAD = ["select", "number"]

CONF_SELECT = "select"
CONF_SELECT_ID = "select_id"
CONF_NUMBER_ID = "number_id"
CONF_STEP_INTERVAL = "step_interval"

screensaver_ns = cg.esphome_ns.namespace("screensaver")
Screensaver = screensaver_ns.class_("Screensaver", cg.Component)
ScreensaverSelect = screensaver_ns.class_("ScreensaverSelect", select.Select)
ScreensaverNumber = screensaver_ns.class_("ScreensaverNumber", number.Number)

# The select options, in Mode enum order (see screensaver.h).
MODE_OPTIONS = ["Off", "Ant", "Pong", "Bricks", "Tetris"]

CONFIG_SCHEMA = cv.ensure_list(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Screensaver),
            cv.GenerateID(CONF_SELECT_ID): cv.declare_id(ScreensaverSelect),
            cv.GenerateID(CONF_NUMBER_ID): cv.declare_id(ScreensaverNumber),
            cv.Optional(CONF_OFFSET_X, default=0): cv.int_range(min=0),
            cv.Optional(CONF_OFFSET_Y, default=0): cv.int_range(min=0),
            # Pause between the animation steps; floored at 1s in C++.
            cv.Optional(CONF_STEP_INTERVAL, default="10s"): cv.positive_time_period_milliseconds,
            # Optional entities: the mode select and the step-pace number.
            cv.Optional(CONF_SELECT): select.select_schema(ScreensaverSelect),
            cv.Optional(CONF_NUMBER): number.number_schema(
                ScreensaverNumber, unit_of_measurement="s"
            ),
        }
    )
)


async def to_code(config: ConfigType) -> None:
    for conf in config:
        var = cg.new_Pvariable(conf[CONF_ID])
        await cg.register_component(var, conf)
        cg.add(var.set_offset(conf[CONF_OFFSET_X], conf[CONF_OFFSET_Y]))
        cg.add(var.set_step_interval(conf[CONF_STEP_INTERVAL].total_milliseconds))

        if (select_config := conf.get(CONF_SELECT)) is not None:
            sel = cg.new_Pvariable(select_config[CONF_ID], var)
            await select.register_select(sel, select_config, options=MODE_OPTIONS)
            cg.add(var.set_select(sel))

        if (number_config := conf.get(CONF_NUMBER)) is not None:
            num = cg.new_Pvariable(number_config[CONF_ID], var)
            await number.register_number(num, number_config, min_value=1.0, max_value=60.0, step=1.0)
            cg.add(var.set_number(num))
