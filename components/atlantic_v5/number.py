import esphome.codegen as cg
from esphome import final_validate
from esphome.components import number
import esphome.config_validation as cv
from esphome.const import CONF_PLATFORM, DEVICE_CLASS_TEMPERATURE, UNIT_CELSIUS

from . import CONF_ATLANTIC_V5_ID, CONF_MODE, MODE_MITM, AtlanticV5Component, atlantic_v5_ns
from .select import CONF_CONTROL_MODE

DEPENDENCIES = ["atlantic_v5"]
CODEOWNERS = ["@jsimonetti"]

# User-supplied parameter (GLOSSARY.md): control() only feeds the hub's own V40
# calculation, never the relay, so it is valid in both modes.
AtlanticV5Number = atlantic_v5_ns.class_("AtlanticV5Number", number.Number, cg.Component)

# Controllable entity (ADR 0001): control() writes into the hub's RelayPolicy.
AtlanticV5ForcedTemperatureNumber = atlantic_v5_ns.class_(
    "AtlanticV5ForcedTemperatureNumber", number.Number, cg.Component
)

CONF_COLD_WATER_TEMPERATURE = "cold_water_temperature"
CONF_FORCED_TEMPERATURE = "forced_temperature"

# Keep in step with FORCED_TEMPERATURE_MIN / FORCED_TEMPERATURE_MAX (types.h),
# which RelayPolicy enforces.
FORCED_TEMPERATURE_MIN = 40.0
FORCED_TEMPERATURE_MAX = 59.0

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_ATLANTIC_V5_ID): cv.use_id(AtlanticV5Component),
        cv.Optional(CONF_COLD_WATER_TEMPERATURE): number.number_schema(
            AtlanticV5Number,
            unit_of_measurement=UNIT_CELSIUS,
            device_class=DEVICE_CLASS_TEMPERATURE,
        ),
        cv.Optional(CONF_FORCED_TEMPERATURE): number.number_schema(
            AtlanticV5ForcedTemperatureNumber,
            unit_of_measurement=UNIT_CELSIUS,
            device_class=DEVICE_CLASS_TEMPERATURE,
        ),
    }
)


def _final_validate(config):
    if CONF_FORCED_TEMPERATURE not in config:
        return
    hub_id = config[CONF_ATLANTIC_V5_ID]
    fconf = final_validate.full_config.get()
    hub_path = fconf.get_path_for_id(hub_id)[:-1]
    hub_conf = fconf.get_config_for_path(hub_path)
    if hub_conf[CONF_MODE] != MODE_MITM:
        raise cv.Invalid(
            "forced_temperature requires atlantic_v5 mode: mitm (rewriting frames only works in MITM mode)",
            path=[CONF_FORCED_TEMPERATURE],
        )
    # Every platform's select entries are in this list, and each may name another hub.
    if not any(
        entry.get(CONF_PLATFORM) == "atlantic_v5"
        and CONF_CONTROL_MODE in entry
        and entry[CONF_ATLANTIC_V5_ID] == hub_id
        for entry in fconf.get("select", [])
    ):
        raise cv.Invalid(
            "forced_temperature requires a control_mode select for the same atlantic_v5 hub "
            "(it only has an effect in the force_temperature control mode)",
            path=[CONF_FORCED_TEMPERATURE],
        )


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    hub = await cg.get_variable(config[CONF_ATLANTIC_V5_ID])
    if CONF_COLD_WATER_TEMPERATURE in config:
        conf = config[CONF_COLD_WATER_TEMPERATURE]
        var = await number.new_number(conf, min_value=0.0, max_value=30.0, step=0.1)
        await cg.register_component(var, conf)
        cg.add(var.set_parent(hub))
    if CONF_FORCED_TEMPERATURE in config:
        conf = config[CONF_FORCED_TEMPERATURE]
        var = await number.new_number(
            conf, min_value=FORCED_TEMPERATURE_MIN, max_value=FORCED_TEMPERATURE_MAX, step=0.1
        )
        await cg.register_component(var, conf)
        cg.add(var.set_parent(hub))
        cg.add(hub.enable_forced_temperature_number())
