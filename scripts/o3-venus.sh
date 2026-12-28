# Xiaomi Pad 9 Pro Max (XRING O3): enable Mali-G2-Ultra-NX via Venus + Zink when socket exists
if [ -S /run/venus/vtest.sock ]; then
  if [ ! -S "${VTEST_SOCKET_NAME:-}" ]; then
    export VTEST_SOCKET_NAME=/run/venus/vtest.sock
  fi
  export VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/virtio_icd.aarch64.json}"
  export GALLIUM_DRIVER="${GALLIUM_DRIVER:-zink}"
  export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-zink}"
  export VN_PERF="${VN_PERF:-no_cmd_batching,no_async_present}"
  export ZINK_DEBUG="${ZINK_DEBUG:-norp}"
  export HYPRLAND_EGL_NO_MODIFIERS="${HYPRLAND_EGL_NO_MODIFIERS:-1}"
fi
