if(NOT CONFIG STREQUAL "Release")
    return()
endif()

set(RELEASE_DIR "${SRC_DIR}/release")
set(STAGE_DIR "${RELEASE_DIR}/package")
set(PLUGINS_DIR "${STAGE_DIR}/plugins")
set(RADIO_DIR "${STAGE_DIR}/VICustomStations/stations/Kanitt-VI-Radio")

file(REMOVE_RECURSE "${STAGE_DIR}")
file(MAKE_DIRECTORY "${PLUGINS_DIR}")
file(MAKE_DIRECTORY "${STAGE_DIR}/docs")
file(MAKE_DIRECTORY "${STAGE_DIR}/VICustomStations/ads")
file(MAKE_DIRECTORY "${STAGE_DIR}/VICustomStations/merges")
file(MAKE_DIRECTORY "${RADIO_DIR}/songs")
file(MAKE_DIRECTORY "${RADIO_DIR}/bumpers")
file(MAKE_DIRECTORY "${RADIO_DIR}/ads")

file(COPY_FILE "${TARGET_FILE}" "${PLUGINS_DIR}/Mikanitt-VI-Custom-Stations.asi" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/README.md" "${STAGE_DIR}/README.md" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/LICENSE" "${STAGE_DIR}/LICENSE" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/docs/STATIONS.md" "${STAGE_DIR}/docs/STATIONS.md" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/docs/MERGING.md" "${STAGE_DIR}/docs/MERGING.md" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/cmake/default/VICustomStations/stations/Kanitt-VI-Radio/metadata.json" "${RADIO_DIR}/metadata.json" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/assets/default-logo.png" "${RADIO_DIR}/logo.png" ONLY_IF_DIFFERENT)

execute_process(
    COMMAND ${CMAKE_COMMAND} -E tar cf "${RELEASE_DIR}/Mikanitt-VI-Custom-Stations.zip" --format=zip
        plugins
        VICustomStations
        README.md
        LICENSE
        docs
    WORKING_DIRECTORY "${STAGE_DIR}"
)
