# The simulated Tandem pump. Portable C but for crypto_mbedtls.c, which takes
# HMAC and EC-JPAKE from mbed TLS (which Kconfig turns on).
idf_component_register(
    SRCS
        src/cartridge.c
        src/crypto_mbedtls.c
        src/delivery.c
        src/frame.c
        src/handlers_control.c
        src/handlers_settings.c
        src/handlers_status.c
        src/history.c
        src/pairing.c
        src/panel.c
        src/pump.c
        src/state.c
        src/tandem_msgs.c
    INCLUDE_DIRS include
    PRIV_REQUIRES mbedtls
)
# What the pump reports of a dose is worked out in doubles, step for step as
# faketandem does: a fused multiply-add would round one of those steps apart.
target_compile_options(${COMPONENT_LIB} PRIVATE -ffp-contract=off)
