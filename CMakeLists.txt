set(srcs "src/core.c" "src/logic.c")
set(requires "bootloader_support" "freertos" "esp_common" "app_update" "esp_partition"
                "console" "esp_http_client" "esp_http_server" "mbedtls" "esp_netif" "nvs_flash" "lwip" "esp_timer")

if(CONFIG_IAP_CONSOLE)
    list(APPEND srcs "src/console.c")
endif()

if(CONFIG_IAP_WEB)
    list(APPEND srcs "src/web.c")
endif()

if(CONFIG_IAP_HTTP)
    list(APPEND srcs "src/http.c")
endif()

if(CONFIG_IAP_FS)
    list(APPEND srcs "src/fs.c")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "src"
                       REQUIRES ${requires})

# idf_component.yml evaluates $CONFIG{IAP_HTTP} against the config of the previous configure run, so
# after the option is turned on this run misses espressif/cjson and http.c would not compile, with no
# new configure run to fix it. Failing at configure time makes the next build configure again, now
# with the new config. cjson must be among this component's own managed requirements: another
# component pulling it into the build is not enough.
if(CONFIG_IAP_HTTP AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_get_property(iap_managed ${COMPONENT_NAME} MANAGED_REQUIRES)
    idf_component_get_property(iap_managed_priv ${COMPONENT_NAME} MANAGED_PRIV_REQUIRES)
    if(NOT "espressif__cjson" IN_LIST iap_managed AND NOT "espressif__cjson" IN_LIST iap_managed_priv)
        message(FATAL_ERROR "esp32_iap: CONFIG_IAP_HTTP needs espressif/cjson, which this configure run "
                            "did not add (sdkconfig changed since the last one): build again")
    endif()
endif()

# The web files, without their comments and gzipped into the build directory (tools/gzip_asset.py:
# reproducible bytes, so an ETag only changes with the file). The update page has a size budget: it is meant to stay minimal.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(python PYTHON)
    function(iap_web_asset src dst)
        add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${dst}"
                           COMMAND "${python}" "${CMAKE_CURRENT_LIST_DIR}/tools/gzip_asset.py"
                                   "${CMAKE_CURRENT_LIST_DIR}/web/${src}" "${CMAKE_CURRENT_BINARY_DIR}/${dst}" ${ARGN}
                           DEPENDS "${CMAKE_CURRENT_LIST_DIR}/web/${src}" "${CMAKE_CURRENT_LIST_DIR}/tools/gzip_asset.py"
                           VERBATIM)
        target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_BINARY_DIR}/${dst}" BINARY)
    endfunction()
    if(CONFIG_IAP_WEB_FALLBACK)
        iap_web_asset(fallback.html fallback.html.gz 2048)
    endif()
    if(CONFIG_IAP_WEB_API)
        iap_web_asset(upload.js upload.js.gz)
    endif()
endif()

# Without the signature check an update source installs any image for this chip and project with
# a newer version: the web plug-in one from whoever reaches the page, the HTTP source one from
# whoever controls the server or the name lookup. A warning, not an error: a closed setup may
# accept that.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if((CONFIG_IAP_WEB OR CONFIG_IAP_HTTP) AND NOT CONFIG_SECURE_SIGNED_ON_UPDATE)
        message(WARNING "esp32_iap: network updates are installed without a signature check, so any image "
                        "for this chip and project with a newer version is accepted. Turn on "
                        "CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT (Security features > Require signed app images); "
                        "see components/esp32_iap/README.md, Signing.")
    endif()
endif()

# A missing signing key fails the build in IDF with the advice to generate one. For a product that
# has shipped that is the one wrong move: its devices refuse images signed with any other key. This
# check gives the way back (the encrypted copy tools/signing_key.py keeps at keys/<key file
# name>.enc). It runs on every build, before this component compiles and so before the image is
# signed: IDF checks only when CMake runs, which a key deleted after configuring never triggers.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES)
    idf_build_get_property(iap_project_dir PROJECT_DIR)
    get_filename_component(iap_key "${CONFIG_SECURE_BOOT_SIGNING_KEY}" ABSOLUTE BASE_DIR "${iap_project_dir}")
    get_filename_component(iap_key_name "${iap_key}" NAME)
    set(iap_key_tool "${CMAKE_CURRENT_LIST_DIR}/tools/signing_key.py")
    string(FIND "${iap_key_tool}" "${iap_project_dir}/" iap_inside)
    if(iap_inside EQUAL 0)
        file(RELATIVE_PATH iap_key_tool "${iap_project_dir}" "${iap_key_tool}")
    endif()
    add_custom_target(esp32_iap_signing_key
        COMMAND "${CMAKE_COMMAND}" "-DKEY=${iap_key}" "-DKEY_REL=${CONFIG_SECURE_BOOT_SIGNING_KEY}"
                "-DENC=${iap_project_dir}/keys/${iap_key_name}.enc" "-DENC_REL=keys/${iap_key_name}.enc"
                "-DTOOL=${iap_key_tool}" -P "${CMAKE_CURRENT_LIST_DIR}/tools/check_signing_key.cmake"
        COMMENT "esp32_iap: checking the signing key"
        VERBATIM)
    add_dependencies(${COMPONENT_LIB} esp32_iap_signing_key)
endif()

# An update needs otadata to switch the boot image and an OTA app partition besides the running
# one to write into. iap_init() checks this on the device; here the table is checked before
# anything is flashed, always: a firmware that can never take an update is not to be built by mistake.
# At build time, not configure time, so menuconfig can still change the table.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND NOT BOOTLOADER_BUILD)
    partition_table_get_partition_info(iap_otadata "--partition-type data --partition-subtype ota" "size")
    partition_table_get_partition_info(iap_factory "--partition-type app --partition-subtype factory" "size")
    set(iap_ota_count 0)
    foreach(n RANGE 0 15)
        partition_table_get_partition_info(iap_ota "--partition-type app --partition-subtype ota_${n}" "size")
        if(iap_ota)
            math(EXPR iap_ota_count "${iap_ota_count} + 1")
            if(iap_ota_count EQUAL 2)
                break()
            endif()
        endif()
    endforeach()
    set(iap_hint "Use a table with otadata and two OTA app partitions (menuconfig: Partition Table,"
                 "\"Two large size OTA partitions\", or a custom CSV).")
    if(NOT iap_otadata)
        fail_at_build_time(esp32_iap_partitions
            "esp32_iap: the partition table has no otadata partition, so an update could never be made the boot image."
            ${iap_hint})
    elseif(iap_ota_count EQUAL 0)
        fail_at_build_time(esp32_iap_partitions
            "esp32_iap: the partition table has no OTA app partition to write an update into."
            ${iap_hint})
    elseif(iap_ota_count EQUAL 1 AND NOT iap_factory)
        fail_at_build_time(esp32_iap_partitions
            "esp32_iap: the partition table has a single OTA app partition and no factory one: the running image is in it, so there is nowhere to write an update."
            ${iap_hint})
    elseif(iap_ota_count EQUAL 1)
        message(WARNING "esp32_iap: a factory partition and a single OTA one: after one update from factory, "
                        "the device has to boot factory again before it can take the next update.")
    endif()
endif()

# A running version that iap_parse_version() (src/logic.c, same grammar) cannot read would make this
# firmware refuse every update for good. Failing at build time, not at configure time, keeps
# menuconfig usable for the case where the version comes from CONFIG_APP_PROJECT_VER.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(CONFIG_APP_PROJECT_VER_FROM_CONFIG)
        set(iap_ver "${CONFIG_APP_PROJECT_VER}")
    else()
        idf_build_get_property(iap_ver PROJECT_VER)
    endif()
    string(REGEX MATCH "^[vVtT]?[0-9.]*" iap_ver_num "${iap_ver}")
    if(NOT iap_ver MATCHES "^[vVtT]?[0-9]+(\\.[0-9]+(\\.[0-9]+)?)?([-+].*)?$"
       OR iap_ver_num MATCHES "[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]")
        fail_at_build_time(esp32_iap_project_ver
            "esp32_iap: firmware version \"${iap_ver}\" cannot be compared, so this firmware would refuse every update."
            "Give it as [v|t]MAJOR[.MINOR[.PATCH]] (at most 9 digits each, t for a test build), optionally followed by -suffix or +suffix:"
            "set(PROJECT_VER \"1.0.0\") before project() in the project CMakeLists.txt, a version.txt,"
            "a git tag such as v1.0 (git describe), or CONFIG_APP_PROJECT_VER.")
    endif()
endif()
