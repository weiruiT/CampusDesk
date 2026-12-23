# Patch libdatachannel's MbedTLS DTLS ReadCallback.
#
# MbedTLS 3.6.5+ reassembles fragmented DTLS 1.2 ClientHello messages and calls
# the transport read callback with a full record buffer (e.g. 16 KiB) while a
# UDP datagram may be only ~1.2 KiB. The callback copies only bufMin bytes but
# used to return the requested length (len), so MbedTLS treated the remaining
# stack memory as another record in the same datagram and failed with
# MBEDTLS_ERR_SSL_INVALID_RECORD (-0x7200).

if(NOT DEFINED LDC_SOURCE_DIR)
    message(FATAL_ERROR "LDC_SOURCE_DIR is not set")
endif()

set(_dtls "${LDC_SOURCE_DIR}/src/impl/dtlstransport.cpp")
if(NOT EXISTS "${_dtls}")
    message(FATAL_ERROR "libdatachannel dtlstransport.cpp not found at ${_dtls}")
endif()

file(READ "${_dtls}" _contents)

set(_old_lf "std::memcpy(buf, message->data(), bufMin);\n\t\t\treturn int(len);")
set(_new_lf "std::memcpy(buf, message->data(), bufMin);\n\t\t\treturn int(bufMin);")
set(_old_crlf "std::memcpy(buf, message->data(), bufMin);\r\n\t\t\treturn int(len);")
set(_new_crlf "std::memcpy(buf, message->data(), bufMin);\r\n\t\t\treturn int(bufMin);")

string(FIND "${_contents}" "${_new_lf}" _patched_lf)
string(FIND "${_contents}" "${_new_crlf}" _patched_crlf)
if(_patched_lf GREATER -1 OR _patched_crlf GREATER -1)
    message(STATUS "libdatachannel MbedTLS ReadCallback already patched")
else()
    string(FIND "${_contents}" "${_old_lf}" _old_lf_pos)
    if(_old_lf_pos GREATER -1)
        string(REPLACE "${_old_lf}" "${_new_lf}" _contents "${_contents}")
    else()
        string(FIND "${_contents}" "${_old_crlf}" _old_crlf_pos)
        if(_old_crlf_pos GREATER -1)
            string(REPLACE "${_old_crlf}" "${_new_crlf}" _contents "${_contents}")
        else()
            message(FATAL_ERROR
                "libdatachannel dtlstransport.cpp: MbedTLS ReadCallback pattern not found; "
                "check the dependency version before upgrading")
        endif()
    endif()
    file(WRITE "${_dtls}" "${_contents}")
    message(STATUS "Patched libdatachannel MbedTLS ReadCallback to return bytes read")
endif()
