FROM ghcr.io/home-assistant/home-assistant:stable

# Extra python packages needed by the foxess_modbus custom integration
# (its pymodbus is vendored inside the component, but slugify/serial come from pip)
RUN pip install --no-cache-dir python-slugify pyserial
