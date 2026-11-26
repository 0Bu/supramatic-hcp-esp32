# Local diagnostic images bind to an explicitly confirmed board at build time.
string(TOLOWER "${SUPRAMATIC_CAPTURE_MAC}" capture_mac)
set(mac_byte "[0-9a-f][0-9a-f]")
if(NOT capture_mac MATCHES "^${mac_byte}:${mac_byte}:${mac_byte}:${mac_byte}:${mac_byte}:${mac_byte}$" OR
   capture_mac STREQUAL "00:00:00:00:00:00" OR capture_mac MATCHES "^[0-9a-f][13579bdf]")
    message(FATAL_ERROR "Supply the confirmed board's unicast MAC via SUPRAMATIC_CAPTURE_MAC")
endif()
string(REPLACE ":" ",0x" capture_mac_bytes "0x${capture_mac}")
