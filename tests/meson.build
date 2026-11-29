test_src = files('nvlist_test.c')

nv_test_executable = executable(
  'nvlist_test',  # Name of the executable
  test_src,
  dependencies: libnv_dep,
  include_directories: inc
)

test('nvlist_test', nv_test_executable)

dtb = custom_target('test_dtb',
    input: 'test.dts',
    output: 'test.dtb',
    command: ['dtc', '-I', 'dts', '-O', 'dtb', '-o', '@OUTPUT@', '@INPUT@']
)

fdt_test_src = files('fdt_test.c')

fdt_test_executable = executable(
  'fdt_test', 
  fdt_test_src,
  dependencies: libfdt_dep,
  include_directories: inc,
)

test_env = environment()
test_env.set('TEST_DTB_FILE', meson.current_build_dir() / 'test.dtb')
test('fdt_test', fdt_test_executable, env: test_env, depends: dtb)

scorpi_header_compile_test_src = files('scorpi_header_compile_test.c')

scorpi_header_compile_test_executable = executable(
  'scorpi_header_compile_test',
  scorpi_header_compile_test_src,
  include_directories: inc,
)

test('scorpi_header_compile_test', scorpi_header_compile_test_executable)

vhost_memory_fds_test = executable(
  'vhost_memory_fds_test',
  files('vhost_memory_fds_test.c', '../src/vhost_user.c'),
  include_directories: inc,
  c_args: ['-UNDEBUG'],
)
test('vhost_memory_fds_test', vhost_memory_fds_test)
vhost_memory_transport_test = executable(
  'vhost_memory_transport_test',
  files('vhost_memory_transport_test.c', '../src/vhost_vmmem.c'),
  include_directories: inc,
  dependencies: uuid_dep,
  c_args: ['-UNDEBUG'],
)
test('vhost_memory_transport_test', vhost_memory_transport_test)

test('vhost_kick_test', find_program('python3'),
  args: [files('vhost_kick_test.py')], timeout: 30)
test('vhost_binding_test', find_program('python3'),
  args: [files('vhost_binding_test.py')], timeout: 30)
test('vhost_reconnect_test', find_program('python3'),
  args: [files('vhost_reconnect_test.py')], timeout: 30)

user_notify_test = executable('user_notify_test', 'user_notify_test.c',
  include_directories: inc, c_args: ['-UNDEBUG'], build_by_default: false)
test('user_notify_test', user_notify_test)

cnc_thread_test_executable = executable(
  'cnc_thread_test',
  files('cnc_thread_test.c') + [libwebsockets_static],
  dependencies: [threads_dep, libwebsockets_dep, libmjson_dep],
  include_directories: [inc, include_directories('../mjson', '../libnv')],
  c_args: ['-UNDEBUG'],
)

test('cnc_thread_test', cnc_thread_test_executable)

compat_src = files('../src/compat.c')

if host_machine.system() == 'linux'
  mevent_linux_test_executable = executable(
    'mevent_linux_test',
    files('mevent_linux_test.c', 'mevent_test_compat.c',
      '../src/mevent_linux.c'),
    dependencies: threads_dep,
    include_directories: [inc, include_directories('../src')],
  )

  test('mevent_linux_test', mevent_linux_test_executable)

  if host_machine.cpu_family() == 'aarch64'
    kvm_smoke_test_executable = executable(
      'kvm_smoke_test',
      files(
        'kvm_smoke_test.c',
        '../src/mem.c',
        '../src/libvmm/common/vmm_instruction_emul.c',
        '../src/libvmm/kvm/vmmapi.c',
        '../src/libvmm/kvm/arm64/kvm_arch.c',
      ),
      dependencies: libutil_dep,
      include_directories: inc,
    )

    test('kvm_smoke_test', kvm_smoke_test_executable)
  endif
endif

scorpi_image_backend_test_executable = executable(
  'scorpi_image_backend_test',
  files(
    '../src/compat.c',
    'scorpi_image_backend_test.c',
    '../src/scorpi_image.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_backend_test', scorpi_image_backend_test_executable)

scorpi_image_open_test_executable = executable(
  'scorpi_image_open_test',
  files(
    '../src/compat.c',
    'scorpi_image_open_test.c',
    '../src/scorpi_image_chain.c',
    '../src/scorpi_image.c',
    '../src/scorpi_image_raw.c',
    '../src/scorpi_image_uri.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_open_test', scorpi_image_open_test_executable)

scorpi_image_uri_test_executable = executable(
  'scorpi_image_uri_test',
  files(
    '../src/compat.c',
    'scorpi_image_uri_test.c',
    '../src/scorpi_image_uri.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_uri_test', scorpi_image_uri_test_executable)

scorpi_image_raw_test_executable = executable(
  'scorpi_image_raw_test',
  files(
    '../src/compat.c',
    'scorpi_image_raw_test.c',
    '../src/scorpi_image_raw.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_raw_test', scorpi_image_raw_test_executable)

scorpi_image_qcow2_test_executable = executable(
  'scorpi_image_qcow2_test',
  files(
    '../src/compat.c',
    'scorpi_image_qcow2_test.c',
    '../src/scorpi_image_chain.c',
    '../src/scorpi_image.c',
    '../src/scorpi_image_qcow2.c',
    '../src/scorpi_image_raw.c',
    '../src/scorpi_image_uri.c',
  ),
  dependencies: [threads_dep, zlib_dep],
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_qcow2_test', scorpi_image_qcow2_test_executable)

scorpi_image_sco_test_executable = executable(
  'scorpi_image_sco_test',
  files(
    '../src/compat.c',
    'scorpi_image_sco_test.c',
    '../src/scorpi_image_chain.c',
    '../src/scorpi_image.c',
    '../src/scorpi_image_raw.c',
    '../src/scorpi_image_sco.c',
    '../src/scorpi_image_uri.c',
    '../src/scorpi_crc32c.c',
    '../src/scorpi_host_sparse.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_sco_test', scorpi_image_sco_test_executable)

scorpi_image_cli_test_executable = executable(
  'scorpi_image_cli_test',
  files('scorpi_image_cli_test.c'),
  include_directories: [inc, include_directories('../src')],
)

scorpi_image_cli_test_env = environment()
scorpi_image_cli_test_env.set('SCORPI_IMAGE_CLI',
  scorpi_image_executable.full_path())
test('scorpi_image_cli_test', scorpi_image_cli_test_executable,
  env: scorpi_image_cli_test_env, depends: scorpi_image_executable)

scorpi_image_chain_test_executable = executable(
  'scorpi_image_chain_test',
  files(
    '../src/compat.c',
    'scorpi_image_chain_test.c',
    '../src/scorpi_image_chain.c',
    '../src/scorpi_image.c',
    '../src/scorpi_image_raw.c',
    '../src/scorpi_image_uri.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_chain_test', scorpi_image_chain_test_executable)

scorpi_image_chain_resolver_test_executable = executable(
  'scorpi_image_chain_resolver_test',
  files(
    '../src/compat.c',
    'scorpi_image_chain_resolver_test.c',
    '../src/scorpi_image_chain.c',
    '../src/scorpi_image.c',
    '../src/scorpi_image_raw.c',
    '../src/scorpi_image_uri.c',
  ),
  dependencies: threads_dep,
  include_directories: [inc, include_directories('../src')],
)

test('scorpi_image_chain_resolver_test', scorpi_image_chain_resolver_test_executable)

scorpi_error_contract_test_src = files('scorpi_error_contract_test.c')

scorpi_error_contract_test_executable = executable(
  'scorpi_error_contract_test',
  scorpi_error_contract_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: inc,
)

test('scorpi_error_contract_test', scorpi_error_contract_test_executable)

libscorpi_test_inc = include_directories('../src/libscorpi')

scorpi_vm_builder_test_src = files('scorpi_vm_builder_test.c')

scorpi_vm_builder_test_executable = executable(
  'scorpi_vm_builder_test',
  scorpi_vm_builder_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_vm_builder_test', scorpi_vm_builder_test_executable)

scorpi_device_builder_test_src = files('scorpi_device_builder_test.c')

scorpi_device_builder_test_executable = executable(
  'scorpi_device_builder_test',
  scorpi_device_builder_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_device_builder_test', scorpi_device_builder_test_executable)

scorpi_vm_add_device_test_src = files('scorpi_vm_add_device_test.c')

scorpi_vm_add_device_test_executable = executable(
  'scorpi_vm_add_device_test',
  scorpi_vm_add_device_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_vm_add_device_test', scorpi_vm_add_device_test_executable)

scorpi_parent_resolution_test_src = files('scorpi_parent_resolution_test.c')

scorpi_parent_resolution_test_executable = executable(
  'scorpi_parent_resolution_test',
  scorpi_parent_resolution_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_parent_resolution_test', scorpi_parent_resolution_test_executable)

scorpi_vm_normalization_test_src = files('scorpi_vm_normalization_test.c')

scorpi_vm_normalization_test_executable = executable(
  'scorpi_vm_normalization_test',
  scorpi_vm_normalization_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_vm_normalization_test', scorpi_vm_normalization_test_executable)

scorpi_yaml_loader_test_src = files('scorpi_yaml_loader_test.c')

scorpi_yaml_loader_test_executable = executable(
  'scorpi_yaml_loader_test',
  scorpi_yaml_loader_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_yaml_loader_test', scorpi_yaml_loader_test_executable)

scorpi_yaml_normalization_rules_test_src = files(
  'scorpi_yaml_normalization_rules_test.c'
)

scorpi_yaml_normalization_rules_test_executable = executable(
  'scorpi_yaml_normalization_rules_test',
  scorpi_yaml_normalization_rules_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test(
  'scorpi_yaml_normalization_rules_test',
  scorpi_yaml_normalization_rules_test_executable
)

scorpi_vm_validation_test_src = files('scorpi_vm_validation_test.c')

scorpi_vm_validation_test_executable = executable(
  'scorpi_vm_validation_test',
  scorpi_vm_validation_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_vm_validation_test', scorpi_vm_validation_test_executable)

scorpi_config_adapter_test_src = files('scorpi_config_adapter_test.c')

scorpi_config_adapter_test_executable = executable(
  'scorpi_config_adapter_test',
  scorpi_config_adapter_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_config_adapter_test', scorpi_config_adapter_test_executable)

scorpi_vm_lifecycle_test_src = files('scorpi_vm_lifecycle_test.c')

scorpi_vm_lifecycle_test_executable = executable(
  'scorpi_vm_lifecycle_test',
  scorpi_vm_lifecycle_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_vm_lifecycle_test', scorpi_vm_lifecycle_test_executable)

scorpi_cli_config_parity_test_src = files('scorpi_cli_config_parity_test.c')

scorpi_cli_config_parity_test_executable = executable(
  'scorpi_cli_config_parity_test',
  scorpi_cli_config_parity_test_src,
  dependencies: [scorpi_kit_dep, libnv_dep],
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_cli_config_parity_test', scorpi_cli_config_parity_test_executable)

scorpi_yaml_api_parity_test_src = files('scorpi_yaml_api_parity_test.c')

scorpi_yaml_api_parity_test_executable = executable(
  'scorpi_yaml_api_parity_test',
  scorpi_yaml_api_parity_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_yaml_api_parity_test', scorpi_yaml_api_parity_test_executable)

scorpi_yaml_file_cli_test_src = files(
  'scorpi_yaml_file_cli_test.c',
  '../src/scorpi_cli.c',
)

scorpi_yaml_file_cli_test_executable = executable(
  'scorpi_yaml_file_cli_test',
  scorpi_yaml_file_cli_test_src,
  dependencies: scorpi_kit_dep,
  include_directories: [inc, libscorpi_test_inc],
)

test('scorpi_yaml_file_cli_test', scorpi_yaml_file_cli_test_executable)

arm64_hyperv_test = executable(
  'arm64_hyperv_test',
  files('arm64_hyperv_test.c', '../src/arch/arm64/hyperv.c'),
  c_args: ['-UNDEBUG'],
  dependencies: threads_dep,
  include_directories: inc,
)
test('arm64_hyperv_test', arm64_hyperv_test)

if hypervisor_backend == 'hvf'
  # No VM is created. Discard unused backend functions and their dependencies.
  hvf_memory_test = executable(
    'hvf_memory_test',
    files('hvf_memory_test.c', '../src/libvmm/hvf/vmmapi.c',
      '../src/arch/arm64/fdt.c'),
    dependencies: [libfdt_dep, libutil_dep],
    include_directories: inc,
    c_args: ['-UNDEBUG'],
    link_args: ['-Wl,-dead_strip'],
  )
  test('hvf_memory_test', hvf_memory_test)

  foreach test_name : ['legacy_framebuffer_test', 'legacy_framebuffer_mode_test',
      'vhost_gpu_ums_test', 'vhost_gpu_display_test', 'hvf_abort_decode_test',
      'hvf_memory_ranges_test', 'hvf_vm_config_test', 'hvf_suspend_request_test',
      'hvf_reset_test']
    regression_test = executable(
      test_name,
      files(test_name + '.c'),
      include_directories: inc,
      c_args: ['-UNDEBUG', '-Wno-unused-function'],
      link_args: ['-Wl,-dead_strip'],
    )
    test(test_name, regression_test)
  endforeach
endif

usb_net_xhci_test = executable(
  'usb_net_xhci_test',
  files('usb_net_xhci_test.c'),
  dependencies: [scorpi_kit_dep, libnv_dep],
  include_directories: inc,
)
test('usb_net_xhci_retry', usb_net_xhci_test, args: ['retry'])
test('usb_net_xhci_short', usb_net_xhci_test, args: ['short'])

usb_kbd_test = executable(
  'usb_kbd_test',
  files('usb_kbd_test.c'),
  dependencies: [scorpi_kit_dep, libnv_dep],
  include_directories: inc,
  c_args: ['-UNDEBUG'],
)
test('usb_kbd_test', usb_kbd_test)

usb_mouse_test = executable(
  'usb_mouse_test',
  files('usb_mouse_test.c'),
  dependencies: [scorpi_kit_dep, libnv_dep],
  include_directories: inc,
  c_args: ['-UNDEBUG'],
)
test('usb_mouse_test', usb_mouse_test)

if host_system == 'darwin'
  usb_audio_test = executable(
    'usb_audio_test',
    files('usb_audio_test.c'),
    dependencies: [scorpi_kit_dep, libnv_dep] + platform_deps,
    include_directories: inc,
    c_args: ['-UNDEBUG'],
  )
  test('usb_audio_test', usb_audio_test)
endif

console_relative_mouse_test = executable(
  'console_relative_mouse_test', files('console_relative_mouse_test.c'),
  dependencies: [scorpi_kit_dep, libnv_dep], include_directories: inc,
  c_args: ['-UNDEBUG'],
)
test('console_relative_mouse_test', console_relative_mouse_test)
