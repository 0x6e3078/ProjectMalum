#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include <stdint.h>

namespace ravyn::serial {

/* IOSerialStreamSync / IORS232SerialStreamSync protocol constants */
inline constexpr uint32_t kPdDataVoid = 0x00u;
inline constexpr uint32_t kPdDataByte = 0x01u;
inline constexpr uint32_t kPdDataLong = 0x03u;
constexpr uint32_t pd_op(uint32_t x) noexcept {
    return x << 2;
}

inline constexpr uint32_t kPdEEoq = kPdDataVoid | pd_op(0u);
inline constexpr uint32_t kPdEActive = kPdDataByte | pd_op(1u);
inline constexpr uint32_t kPdETxqSize = kPdDataLong | pd_op(2u);
inline constexpr uint32_t kPdERxqSize = kPdDataLong | pd_op(3u);
inline constexpr uint32_t kPdETxqLowWater = kPdDataLong | pd_op(4u);
inline constexpr uint32_t kPdERxqLowWater = kPdDataLong | pd_op(5u);
inline constexpr uint32_t kPdETxqHighWater = kPdDataLong | pd_op(6u);
inline constexpr uint32_t kPdERxqHighWater = kPdDataLong | pd_op(7u);
inline constexpr uint32_t kPdETxqAvailable = kPdDataLong | pd_op(8u);
inline constexpr uint32_t kPdERxqAvailable = kPdDataLong | pd_op(9u);
inline constexpr uint32_t kPdETxqFlush = kPdDataVoid | pd_op(10u);
inline constexpr uint32_t kPdERxqFlush = kPdDataLong | pd_op(11u);
inline constexpr uint32_t kPdEDataRate = kPdDataLong | pd_op(12u);
inline constexpr uint32_t kPdERxDataRate = kPdDataLong | pd_op(13u);
inline constexpr uint32_t kPdEDataSize = kPdDataLong | pd_op(14u);
inline constexpr uint32_t kPdERxDataSize = kPdDataLong | pd_op(15u);
inline constexpr uint32_t kPdEDataIntegrity = kPdDataLong | pd_op(16u);
inline constexpr uint32_t kPdERxDataIntegrity = kPdDataLong | pd_op(17u);
inline constexpr uint32_t kPdEDelay = kPdDataLong | pd_op(18u);
inline constexpr uint32_t kPdEDataLatency = kPdDataLong | pd_op(19u);
inline constexpr uint32_t kPdEFlowControl = kPdDataLong | pd_op(20u);
inline constexpr uint32_t kPdEValidDataByte = kPdDataByte | pd_op(21u);
inline constexpr uint32_t kPdEExtClockMode = kPdDataLong | pd_op(28u);
inline constexpr uint32_t kPdRs232EMinLatency = kPdDataByte | pd_op(57u);
inline constexpr uint32_t kPdRs232EXoffByte = kPdDataByte | pd_op(58u);
inline constexpr uint32_t kPdRs232EXonByte = kPdDataByte | pd_op(59u);
inline constexpr uint32_t kPdRs232EStopBits = kPdDataLong | pd_op(60u);
inline constexpr uint32_t kPdRs232ERxStopBits = kPdDataLong | pd_op(61u);
inline constexpr uint32_t kPdRs232ELineBreak = kPdDataByte | pd_op(62u);

inline constexpr uint32_t kPdSAcquired = 0x80000000u;
inline constexpr uint32_t kPdSActive = 0x40000000u;
inline constexpr uint32_t kPdSTxEnable = 0x20000000u;
inline constexpr uint32_t kPdSTxBusy = 0x10000000u;
inline constexpr uint32_t kPdSTxEvent = 0x08000000u;
inline constexpr uint32_t kPdSTxqEmpty = 0x04000000u;
inline constexpr uint32_t kPdSTxqLowWater = 0x02000000u;
inline constexpr uint32_t kPdSTxqHighWater = 0x01000000u;
inline constexpr uint32_t kPdSTxqFull = 0x00800000u;
inline constexpr uint32_t kPdSRxEnable = 0x00400000u;
inline constexpr uint32_t kPdSRxEvent = 0x00100000u;
inline constexpr uint32_t kPdSRxqEmpty = 0x00080000u;
inline constexpr uint32_t kPdSRxqHighWater = 0x00020000u;
inline constexpr uint32_t kPdSRxqFull = 0x00010000u;

/* TIOCM_* RS232 status bits */
inline constexpr uint32_t kPdRs232SDtr = 0x00000002u;
inline constexpr uint32_t kPdRs232SRts = 0x00000004u;
inline constexpr uint32_t kPdRs232SCts = 0x00000020u;
inline constexpr uint32_t kPdRs232SCar = 0x00000040u;
inline constexpr uint32_t kPdRs232SDsr = 0x00000100u;

} // namespace ravyn::serial
