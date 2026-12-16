// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "iot_contract.h"
#include "iot_gas_contract.h"
#include "flow_hourly.h"
#include <limits>

namespace fort { namespace lora_app {

constexpr uint8_t MAGIC=0x4D,VERSION=1,GAS_PROFILE=flow_meter::TRACE_PROFILE;
// Keep this in step with the Adaptive-LoRa Gateway's provisioned application ceiling.
constexpr size_t PAYLOAD_CEILING=32;
constexpr size_t MAX_BYTES=PAYLOAD_CEILING;
enum Kind:uint8_t{POWER_CHECKPOINT=1,POWER_TELEMETRY=2,GAS_HOURLY=3,STATION_STATUS=4};
// STATION_STATUS: link heartbeat sent while the station has nothing else to
// deliver, so the Gateway sees a synchronised Client without a meter reading.
// `index` carries these flags; it never carries a measurement.
enum StatusFlag:uint8_t{STATUS_METER_ONLINE=1,STATUS_READING_FRESH=2,STATUS_CLOCK_VALID=4,STATUS_HTTPS_ONLINE=8};
constexpr uint8_t STATUS_FLAGS=0x0F;
inline uint32_t deviceFingerprint(const char *deviceId){
  uint32_t crc=0xffffffffu;
  for(;*deviceId;++deviceId){
    crc^=static_cast<uint8_t>(*deviceId);
    for(unsigned bit=0;bit<8;++bit)crc=(crc>>1)^(0xedb88320u&(0u-(crc&1u)));
  }
  return crc^0xffffffffu;
}

struct Record{
  uint8_t kind=0,profile=0,index=0;bool currentPresent=false;
  uint32_t key=0,sequence=0,started=0,captured=0;
  double energy=0,currentA=0;
  flow_meter::Sample gas{};
  uint32_t deviceFingerprint=0;
};

namespace detail {
constexpr size_t CHECKPOINT_BYTES=17,TELEMETRY_BYTES=25,LEGACY_STATUS_BYTES=13,STATUS_BYTES=17;
constexpr size_t CURRENT_BYTES=TELEMETRY_BYTES+sizeof(float);
constexpr size_t GAS_BYTES=16+4*sizeof(float);
static_assert(CHECKPOINT_BYTES<=PAYLOAD_CEILING,"Checkpoint exceeds application budget");
static_assert(CURRENT_BYTES<=PAYLOAD_CEILING,"Telemetry exceeds application budget");
static_assert(GAS_BYTES<=PAYLOAD_CEILING,"Hourly gas exceeds application budget");

inline bool wireDay(uint32_t day){
  return day<=UINT16_MAX&&validCaptureDayNumber(day);
}

inline bool wireCurrent(double current){
  const double limit=std::numeric_limits<float>::max();
  return std::isfinite(current)&&current>=-limit&&current<=limit;
}

inline size_t recordSize(const Record &r){
  if(r.kind==GAS_HOURLY)
    return r.profile==GAS_PROFILE&&r.index<flow_meter::HOURS_PER_DAY&&!r.currentPresent&&
      wireDay(r.key)&&std::isfinite(r.gas.total)&&
      flow_meter::admitted(flow_meter::hourAt(r.key,r.index),r.started,r.captured)?GAS_BYTES:0;
  if(r.kind==STATION_STATUS)
    return (!r.profile||r.profile==GAS_PROFILE||profiles::valid(r.profile))&&!(r.index&~STATUS_FLAGS)&&
      !r.currentPresent&&r.key&&r.sequence?STATUS_BYTES:0;
  if(!profiles::valid(r.profile))return 0;
  if(r.kind==POWER_CHECKPOINT)
    return !r.currentPresent&&wireDay(r.key)&&
      iot::checkpointReadingValid(r.key,r.index,r.started,r.captured,r.energy)?CHECKPOINT_BYTES:0;
  if(r.kind!=POWER_TELEMETRY||r.index||!r.key||!r.sequence||!std::isfinite(r.energy))return 0;
  if(!r.currentPresent)return TELEMETRY_BYTES;
  return wireCurrent(r.currentA)?CURRENT_BYTES:0;
}
} // namespace detail

inline size_t encode(const Record &r,uint8_t (&out)[MAX_BYTES]){
  using flow_meter::putNumber;
  const size_t size=detail::recordSize(r);
  if(!size)return 0;
  out[0]=MAGIC;out[1]=VERSION;out[2]=r.kind;
  switch(r.kind){
    case POWER_CHECKPOINT:{
      const uint32_t target=captureTarget(r.key,r.index);
      out[3]=r.profile;out[4]=r.index;
      putNumber<uint16_t>(out+5,uint16_t(r.key));
      out[7]=uint8_t(r.started-target);out[8]=uint8_t(r.captured-target);
      putNumber<uint64_t>(out+9,r.energy);
      break;
    }
    case POWER_TELEMETRY:
      out[3]=r.profile;out[4]=r.currentPresent?1:0;
      putNumber<uint32_t>(out+5,r.key);
      putNumber<uint32_t>(out+9,r.sequence);
      putNumber<uint32_t>(out+13,r.captured);
      putNumber<uint64_t>(out+17,r.energy);
      if(r.currentPresent)putNumber<uint32_t>(out+25,float(r.currentA));
      break;
    case STATION_STATUS:
      out[3]=r.profile;out[4]=r.index;
      putNumber<uint32_t>(out+5,r.key);
      putNumber<uint32_t>(out+9,r.sequence);
      putNumber<uint32_t>(out+13,r.deviceFingerprint);
      break;
    case GAS_HOURLY:{
      const uint32_t target=flow_meter::hourAt(r.key,r.index);
      out[3]=r.index;
      putNumber<uint16_t>(out+4,uint16_t(r.key));
      out[6]=uint8_t(r.started-target);out[7]=uint8_t(r.captured-target);
      putNumber<uint64_t>(out+8,r.gas.total);
      putNumber<uint32_t>(out+16,r.gas.temperature);
      putNumber<uint32_t>(out+20,r.gas.pressure);
      putNumber<uint32_t>(out+24,r.gas.actual);
      putNumber<uint32_t>(out+28,r.gas.standard);
      break;
    }
  }
  return size;
}

inline bool decode(const uint8_t *bytes,size_t size,Record &out){
  using flow_meter::getNumber;
  using namespace detail;
  if(!bytes||size<3||bytes[0]!=MAGIC||bytes[1]!=VERSION)return false;
  Record r{};
  r.kind=bytes[2];
  switch(r.kind){
    case POWER_CHECKPOINT:{
      if(size!=CHECKPOINT_BYTES)return false;
      r.profile=bytes[3];r.index=bytes[4];r.key=getNumber<uint16_t,uint16_t>(bytes+5);
      if(r.index>=CAPTURE_COUNT||!wireDay(r.key))return false;
      const uint32_t target=captureTarget(r.key,r.index);
      r.started=target+bytes[7];r.captured=target+bytes[8];
      r.energy=getNumber<uint64_t,double>(bytes+9);
      break;
    }
    case POWER_TELEMETRY:
      if(size<TELEMETRY_BYTES||bytes[4]>1)return false;
      r.profile=bytes[3];r.currentPresent=bytes[4]!=0;
      if(size!=(r.currentPresent?CURRENT_BYTES:TELEMETRY_BYTES))return false;
      r.key=getNumber<uint32_t,uint32_t>(bytes+5);
      r.sequence=getNumber<uint32_t,uint32_t>(bytes+9);
      r.captured=getNumber<uint32_t,uint32_t>(bytes+13);
      r.energy=getNumber<uint64_t,double>(bytes+17);
      if(r.currentPresent)r.currentA=getNumber<uint32_t,float>(bytes+25);
      break;
    case STATION_STATUS:
      if(size!=LEGACY_STATUS_BYTES&&size!=STATUS_BYTES)return false;
      r.profile=bytes[3];r.index=bytes[4];
      r.key=getNumber<uint32_t,uint32_t>(bytes+5);
      r.sequence=getNumber<uint32_t,uint32_t>(bytes+9);
      if(size==STATUS_BYTES)r.deviceFingerprint=getNumber<uint32_t,uint32_t>(bytes+13);
      break;
    case GAS_HOURLY:{
      if(size!=GAS_BYTES)return false;
      r.profile=GAS_PROFILE;r.index=bytes[3];r.key=getNumber<uint16_t,uint16_t>(bytes+4);
      if(r.index>=flow_meter::HOURS_PER_DAY||!wireDay(r.key))return false;
      const uint32_t target=flow_meter::hourAt(r.key,r.index);
      r.started=target+bytes[6];r.captured=target+bytes[7];
      r.gas.total=getNumber<uint64_t,double>(bytes+8);
      r.gas.temperature=getNumber<uint32_t,float>(bytes+16);
      r.gas.pressure=getNumber<uint32_t,float>(bytes+20);
      r.gas.actual=getNumber<uint32_t,float>(bytes+24);
      r.gas.standard=getNumber<uint32_t,float>(bytes+28);
      break;
    }
    default:return false;
  }
  if(!recordSize(r))return false;
  out=r;return true;
}

inline bool toWebsiteEvent(const Record &r,const iot::Binding &binding,iot::Event &out){
  if(!detail::recordSize(r)||r.kind==STATION_STATUS){out=iot::Event{};return false;}
  if(r.kind==POWER_CHECKPOINT)
    return iot::checkpointEvent(r.key,r.index,r.profile,r.started,r.captured,r.energy,binding,out);
  if(r.kind==POWER_TELEMETRY){
    if(strncmp(profiles::get(r.profile).key,binding.profile,sizeof(binding.profile))){
      out=iot::Event{};return false;
    }
    return iot::telemetry(r.captured,r.energy,binding,r.key,r.sequence,out,
                          r.currentPresent,r.currentPresent?double(float(r.currentA)):0.0);
  }
  flow_meter::HourlyRecord record{};
  record.started=r.started;record.captured=r.captured;record.sample=r.gas;
  return iot::gasCheckpoint(flow_meter::hourAt(r.key,r.index),record,binding,out);
}

}} // namespace fort::lora_app
