# SPDX-License-Identifier: MIT
# Run with cmake -P on every build: -DKEY=<key file> -DKEY_REL=<as configured> -DENC=<encrypted copy>
# -DENC_REL=<relative to the project> -DTOOL=<signing_key.py as it is to be typed>.
if(EXISTS "${KEY}")
    return()
endif()
if(EXISTS "${ENC}")
    message(NOTICE
        "esp32_iap: the signing key ${KEY_REL} is missing, but its encrypted copy ${ENC_REL} is here.\n"
        "Decrypt it with\n"
        "\tpython ${TOOL} unlock\n"
        "Do NOT generate a new key as IDF suggests: devices running firmware signed with this key\n"
        "refuse images signed with any other.")
else()
    message(NOTICE
        "esp32_iap: the signing key ${KEY_REL} is missing and has no encrypted copy ${ENC_REL}.\n"
        "For a new product create both with\n"
        "\tpython ${TOOL} init\n"
        "If firmware signed for this product has shipped, restore its key from the backup instead:\n"
        "devices refuse images signed with any other key.")
endif()
message(FATAL_ERROR "Failing the build (see the lines above)")
