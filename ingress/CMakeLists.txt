# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_ingress STATIC src/config.cc src/metrics.cc src/retry.cc)
target_include_directories(tiering_ingress PUBLIC include)
target_link_libraries(tiering_ingress PUBLIC tiering_core tiering_options)

tiering_test(ingress_config_test SOURCES tests/config_test.cc LIBS tiering_ingress)
tiering_test(ingress_metrics_test SOURCES tests/metrics_test.cc LIBS tiering_ingress)
tiering_test(ingress_retry_test SOURCES tests/retry_test.cc LIBS tiering_ingress)
