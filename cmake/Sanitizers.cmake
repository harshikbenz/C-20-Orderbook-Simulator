# ASan + UBSan for every target, third-party included, so instrumentation is consistent.
# Included before dependencies are fetched. Never benchmark a sanitizer build.
if(LOB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all
                      -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
