#pragma once

#include <string_view>

#include "aeronet/http2-process-result-error-msg.hpp"

namespace aeronet::http2 {

constexpr std::string_view ConvertProcessResultErrorMsgToSv(ErrorMsg msg) {
  switch (msg) {
    case ErrorMsg::NoError:
      return "No Error";
    case ErrorMsg::InvalidConnectionPreface:
      return "Invalid Connection Preface";
    case ErrorMsg::ExpectedSETTINGSFrame:
      return "Expected SETTINGS Frame";
    case ErrorMsg::FrameExceedsMaximumSize:
      return "Frame Exceeds Maximum Size";
    case ErrorMsg::ExpectedCONTINUATIONFrame:
      return "Expected CONTINUATION Frame";
    case ErrorMsg::UnexpectedPUSH_PROMISE:
      return "Unexpected PUSH_PROMISE";
    case ErrorMsg::DATAFrameOnStreamZero:
      return "DATA Frame On Stream Zero";
    case ErrorMsg::InvalidPaddingInDATAFrame:
      return "Invalid Padding In DATA Frame";
    case ErrorMsg::InvalidDATAFrame:
      return "Invalid DATA Frame";
    case ErrorMsg::DATAOnClosedStream:
      return "DATA On Closed Stream";
    case ErrorMsg::DATAOnIdleStream:
      return "DATA On Idle Stream";
    case ErrorMsg::TooManyEmptyFrames:
      return "Too Many Empty Frames";
    case ErrorMsg::ConnectionFlowControlExceeded:
      return "Connection Flow Control Exceeded";
    case ErrorMsg::HEADERSFrameOnStreamZero:
      return "HEADERS Frame On Stream Zero";
    case ErrorMsg::InvalidPaddingInHEADERSFrame:
      return "Invalid Padding In HEADERS Frame";
    case ErrorMsg::InvalidHEADERSFrame:
      return "Invalid HEADERS Frame";
    case ErrorMsg::ServerInitiatedStreamIdFromClient:
      return "Server Initiated Stream Id From Client";
    case ErrorMsg::HEADERSOnIdleStream:
      return "HEADERS On Idle Stream";
    case ErrorMsg::StreamIdNotIncreasing:
      return "Stream Id Not Increasing";
    case ErrorMsg::StreamFlowControlExceeded:
      return "Stream Flow Control Exceeded";
    case ErrorMsg::StreamDependsOnItself:
      return "Stream Depends On Itself";
    case ErrorMsg::HeaderBlockTooLarge:
      return "Header Block Too Large";
    case ErrorMsg::HeaderListTooLarge:
      return "Header List Too Large";
    case ErrorMsg::InvalidStreamStateForHEADERS:
      return "Invalid Stream State For HEADERS";
    case ErrorMsg::MalformedFieldSection:
      return "Malformed Field Section";
    case ErrorMsg::HPACKDecodingFailed:
      return "HPACK Decoding Failed";
    case ErrorMsg::PRIORITYFrameOnStreamZero:
      return "PRIORITY Frame On Stream Zero";
    case ErrorMsg::InvalidPRIORITYFrame:
      return "Invalid PRIORITY Frame";
    case ErrorMsg::TooManyPRIORITYFrames:
      return "Too Many PRIORITY Frames";
    case ErrorMsg::RST_STREAMFrameOnStreamZero:
      return "RST_STREAM Frame On Stream Zero";
    case ErrorMsg::InvalidRST_STREAMFrame:
      return "Invalid RST_STREAM Frame";
    case ErrorMsg::RST_STREAMOnIdleStream:
      return "RST_STREAM On Idle Stream";
    case ErrorMsg::TooManyResetStreams:
      return "Too Many Reset Streams";
    case ErrorMsg::SETTINGSFrameOnNonZeroStream:
      return "SETTINGS Frame On Non Zero Stream";
    case ErrorMsg::InvalidSETTINGSFrame:
      return "Invalid SETTINGS Frame";
    case ErrorMsg::InvalidENABLE_PUSHValue:
      return "Invalid ENABLE_PUSH Value";
    case ErrorMsg::InitialWindowSizeTooLarge:
      return "Initial Window Size Too Large";
    case ErrorMsg::WindowSizeUpdateOverflow:
      return "Window Size Update Overflow";
    case ErrorMsg::InvalidMAX_FRAMESize:
      return "Invalid MAX_FRAME Size";
    case ErrorMsg::PINGFrameOnNonZeroStream:
      return "PING Frame On Non Zero Stream";
    case ErrorMsg::InvalidPINGFrame:
      return "Invalid PING Frame";
    case ErrorMsg::GOAWAYFrameOnNonZeroStream:
      return "GOAWAY Frame On Non Zero Stream";
    case ErrorMsg::InvalidGOAWAYFrame:
      return "Invalid GOAWAY Frame";
    case ErrorMsg::InvalidWINDOW_UPDATEFrame:
      return "Invalid WINDOW_UPDATE Frame";
    case ErrorMsg::WINDOW_UPDATEOnIdleStream:
      return "WINDOW_UPDATE On Idle Stream";
    case ErrorMsg::ZeroWINDOW_UPDATEIncrement:
      return "Zero WINDOW_UPDATE Increment";
    case ErrorMsg::ZeroWINDOW_UPDATEIncrementOnConnection:
      return "Zero WINDOW_UPDATE Increment On Connection";
    case ErrorMsg::ConnectionWindowOverflow:
      return "Connection Window Overflow";
    case ErrorMsg::StreamWindowOverflow:
      return "Stream Window Overflow";
    case ErrorMsg::CONTINUATIONOnWrongStream:
      return "CONTINUATION On Wrong Stream";
    case ErrorMsg::UnexpectedCONTINUATIONFrame:
      return "Unexpected CONTINUATION Frame";
    case ErrorMsg::SETTINGSTimeout:
      return "SETTINGS Timeout";
    case ErrorMsg::PINGTimeout:
      return "PING Timeout";
    case ErrorMsg::HeaderBlockTimeout:
      return "Header Block Timeout";
    case ErrorMsg::MaxStreamsPerConnectionReached:
      return "Max Streams Per Connection Reached";
    case ErrorMsg::ServerDraining:
      return "Server Draining";
    case ErrorMsg::IdleTimeout:
      return "Idle Timeout";
    default:
      return "Unknown Error";
  }
}

}  // namespace aeronet::http2
