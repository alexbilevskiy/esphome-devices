"""Xiaomi LDS02RR 2D LiDAR driver for ESP32 (ESP-IDF only).

Reads the 115200-baud XV11-family packet stream over a dedicated UART, runs
the motor PID that holds the sensor at its target scan rate (the LDS02RR has
no onboard motor controller and degrades badly off its ~5 Hz setpoint - at
7.1 Hz we measured ~34% lost frames and ~68% invalid returns; at 5 Hz, 100%
valid), and serves a self-contained radar page plus /scan.json from a small
ESP-IDF HTTP server (port 8080 by default).

Protocol reference: kaiaai/LDS (LDS_NEATO_XV11) and the host-verified Python
port kaiaai/lds2d; both used as references only - this component is written
from scratch on ESPHome primitives.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import output, sensor, uart
from esphome.const import CONF_ID

DEPENDENCIES = ["uart", "output"]
AUTO_LOAD = ["sensor"]

CONF_UART_ID = "uart_id"
CONF_MOTOR_OUTPUT = "motor_output"
CONF_TARGET_HZ = "target_hz"
CONF_WEB_PORT = "web_port"
CONF_KP = "kp"
CONF_KI = "ki"
CONF_KD = "kd"
CONF_INITIAL_DUTY = "initial_duty"
CONF_SCAN_RATE = "scan_rate"
CONF_POINTS = "points"
CONF_NEAREST = "nearest"
CONF_NEAREST_ANGLE = "nearest_angle"

lidar_ns = cg.esphome_ns.namespace("lidar")
Lidar = lidar_ns.class_("Lidar", cg.Component)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(Lidar),
        cv.Required(CONF_UART_ID): cv.use_id(uart.UARTComponent),
        cv.Required(CONF_MOTOR_OUTPUT): cv.use_id(output.FloatOutput),
        # The LDS02RR streams garbage off its ~5 Hz setpoint; do not drift far.
        cv.Optional(CONF_TARGET_HZ, default=5.0): cv.float_range(min=2.0, max=6.0),
        # Motor PID gains. The stock kaiaai values (kp 3e-3, ki 1e-3, kd 0)
        # limit-cycle this motor full-on/full-off: the integral outruns the
        # mechanical response. Defaults are detuned for stability; tune live
        # while watching the 1 Hz "scan ... duty ..." debug log line.
        cv.Optional(CONF_KP, default=0.001): cv.float_,
        cv.Optional(CONF_KI, default=0.0001): cv.float_,
        # Small on purpose: the measured RPM still moves a few RPM per tick
        # even after the EMA filter, and a hot kd turns that into full-scale
        # duty swings (the 0.05 first guess slammed the motor on/off).
        cv.Optional(CONF_KD, default=0.01): cv.float_,
        cv.Optional(CONF_INITIAL_DUTY, default=0.5): cv.float_range(min=0.0, max=1.0),
        # 0 disables the radar web server.
        cv.Optional(CONF_WEB_PORT, default=8080): cv.port,
        # Derived entities, published at 1 Hz. All optional.
        cv.Optional(CONF_SCAN_RATE): sensor.sensor_schema(
            unit_of_measurement="Hz", accuracy_decimals=2
        ),
        cv.Optional(CONF_POINTS): sensor.sensor_schema(accuracy_decimals=0),
        cv.Optional(CONF_NEAREST): sensor.sensor_schema(
            unit_of_measurement="mm", accuracy_decimals=0
        ),
        cv.Optional(CONF_NEAREST_ANGLE): sensor.sensor_schema(
            unit_of_measurement="°", accuracy_decimals=0
        ),
    }
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    uart_component = await cg.get_variable(config[CONF_UART_ID])
    cg.add(var.set_uart(uart_component))
    motor_output = await cg.get_variable(config[CONF_MOTOR_OUTPUT])
    cg.add(var.set_motor_output(motor_output))
    cg.add(var.set_target_hz(config[CONF_TARGET_HZ]))
    cg.add(var.set_pid_gains(config[CONF_KP], config[CONF_KI], config[CONF_KD]))
    cg.add(var.set_initial_duty(config[CONF_INITIAL_DUTY]))
    cg.add(var.set_web_port(config[CONF_WEB_PORT]))

    for key, setter in (
        (CONF_SCAN_RATE, "set_scan_rate_sensor"),
        (CONF_POINTS, "set_points_sensor"),
        (CONF_NEAREST, "set_nearest_sensor"),
        (CONF_NEAREST_ANGLE, "set_nearest_angle_sensor"),
    ):
        if (conf := config.get(key)) is not None:
            sens = cg.new_Pvariable(conf[CONF_ID])
            await sensor.register_sensor(sens, conf)
            cg.add(getattr(var, setter)(sens))
