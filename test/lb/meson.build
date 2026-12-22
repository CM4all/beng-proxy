test(
  'TestLbTcp',
  executable(
    'TestLbTcp',
    'TestLbTcp.cxx',
    include_directories: inc,
    dependencies: [
      fmt_dep,
      io_dep,
      io_linux_dep,
      net_dep,
      ssl_dep,
      system_dep,
      util_dep,
      gtest,
    ],
  ),
  depends: [
    beng_lb,
  ],
)
