if(NOT CONFIG STREQUAL "Release")
    return()
endif()

set(RELEASE_DIR "${SRC_DIR}/release")
set(RADIO_DIR "${RELEASE_DIR}/default/VICustomStations/stations/Kanitt-VI-Radio")

file(MAKE_DIRECTORY "${RADIO_DIR}")
file(COPY_FILE "${TARGET_FILE}" "${RELEASE_DIR}/Mikanitt-VI-Custom-Stations.asi" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/cmake/install-Mikanitt-VI-Custom-Stations.bat" "${RELEASE_DIR}/install-Mikanitt-VI-Custom-Stations.bat" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/cmake/default/VICustomStations/stations/Kanitt-VI-Radio/metadata.json" "${RADIO_DIR}/metadata.json" ONLY_IF_DIFFERENT)
file(COPY_FILE "${SRC_DIR}/assets/default-logo.png" "${RADIO_DIR}/logo.png" ONLY_IF_DIFFERENT)
