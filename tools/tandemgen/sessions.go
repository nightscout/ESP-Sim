package main

import (
	"encoding/binary"
	"encoding/hex"
	"time"
)

type params = map[string]interface{}

// paired starts a session the way most scripts do: connected, subscribed and
// under the fixed session key.
func (s *script) paired() {
	s.at(sessionStart)
	s.connect(23)
	s.key(sessionKey)
}

func (s *script) status(names ...string) {
	for _, n := range names {
		s.request(chrCurrentStatus, n, nil)
	}
}

func (s *script) control(name string, p params) { s.request(chrControl, name, p) }

func raw(b ...byte) params { return params{"raw": hex.EncodeToString(b)} }

func u16(v int) []byte { return binary.LittleEndian.AppendUint16(nil, uint16(v)) }
func u32(v int) []byte { return binary.LittleEndian.AppendUint32(nil, uint32(v)) }

func cat(parts ...[]byte) []byte {
	var out []byte
	for _, p := range parts {
		out = append(out, p...)
	}
	return out
}

// bolus is an InitiateBolusRequest's cargo, which its constructor would refuse below 0.05 U.
func bolus(milliunits, id int) params {
	return raw(cat(u32(milliunits), u16(id), make([]byte, 31))...)
}

// tempRate is a SetTempRateRequest's cargo, which its constructor would refuse outside what a pump takes.
func tempRate(minutes, percent int) params {
	return raw(cat(u32(minutes*60*1000), u16(percent))...)
}

// dismiss is a DismissNotificationRequest's cargo: the bit, and pumpX2's AamType.
func dismiss(bit, aamType int) params {
	return raw(cat(u32(bit), []byte{byte(aamType), 0})...)
}

// segment is a SetIDPSegmentRequest's cargo. Operations: 0 modify, 1 create, 2 delete.
func segment(idp, index, operation, startMinute, basal, carbRatio, targetBG, isf int) params {
	return raw(cat([]byte{byte(idp), 0, byte(index), byte(operation)}, u16(startMinute), u16(basal), u32(carbRatio),
		u16(targetBG), u16(isf), []byte{31})...)
}

// history asks for the whole log: its status, then every record back from the newest.
func (s *script) history(newest int) {
	s.status("HistoryLogStatusRequest")
	s.request(chrCurrentStatus, "HistoryLogRequest", params{"startLog": newest, "numberOfLogs": newest})
}

// Every read of what is being delivered.
var deliveryReads = []string{
	"CurrentBasalStatusRequest", "CurrentBolusStatusRequest", "LastBolusStatusRequest", "LastBolusStatusV2Request",
	"LastBolusStatusV3Request", "TempRateRequest", "InsulinStatusRequest", "ControlIQIOBRequest",
	"NonControlIQIOBRequest",
}

// Every read of what stands on the pump.
var notificationReads = []string{
	"AlertStatusRequest", "AlarmStatusRequest", "ReminderStatusRequest", "CGMAlertStatusRequest",
	"MalfunctionStatusRequest", "HighestAamRequest",
}

// sessions are the scripted exchanges both pumps must answer alike. The
// generator records faketandem's answers into test/host/golden_tandem.h, for
// the C pump's own tests to replay, and -check runs them on both, live.
var sessions = []session{
	{"hello", func(s *script) {
		s.at(sessionStart)
		s.connect(23)
		s.request(chrCurrentStatus, "ApiVersionRequest", nil)
		s.request(chrCurrentStatus, "TimeSinceResetRequest", nil)
		s.advance(90 * time.Second)
		s.request(chrCurrentStatus, "TimeSinceResetRequest", nil)
		// Before pairing, nothing else is answered.
		s.request(chrCurrentStatus, "CurrentBasalStatusRequest", nil)
		s.disconnect()
	}},
	{"larger_mtu", func(s *script) {
		s.at(sessionStart)
		s.connect(185)
		s.request(chrCurrentStatus, "ApiVersionRequest", nil)
		s.request(chrCurrentStatus, "TimeSinceResetRequest", nil)
		s.disconnect()
	}},
	{"damaged_and_unknown", func(s *script) {
		s.at(sessionStart)
		s.connect(23)
		// A CRC that does not hold, a fragment too short to be one, an opcode no request has.
		s.raw(chrCurrentStatus, "bad CRC", []byte{0x00, 0x05, 0x20, 0x05, 0x00, 0x00, 0x00})
		s.raw(chrCurrentStatus, "one byte", []byte{0x00})
		s.raw(chrCurrentStatus, "no such opcode", []byte{0x00, 0x06, 0xf1, 0x06, 0x00, 0x8f, 0x5d})
		s.request(chrCurrentStatus, "ApiVersionRequest", nil)
		s.disconnect()
	}},

	// ---- status reads ---------------------------------------------------------

	{"status_static", func(s *script) {
		s.paired()
		s.status("BasalIQSettingsRequest", "PumpGlobalsRequest", "CurrentEGVGuiDataRequest", "HomeScreenMirrorRequest",
			"CGMStatusRequest", "ControlIQSleepScheduleRequest", "BasalIQStatusRequest", "ExtendedBolusStatusRequest",
			"ExtendedBolusStatusV2Request", "LastBGRequest", "LocalizationRequest", "PumpSettingsRequest",
			"PumpVersionRequest", "BleSoftwareInfoRequest", "GetSavedG7PairingCodeRequest",
			"CurrentActiveIdpValuesRequest", "PumpFeaturesV1Request", "PumpVersionBRequest", "CgmStatusV2Request",
			"CurrentEgvGuiDataV2Request", "CGMHardwareInfoRequest", "CGMGlucoseAlertSettingsRequest",
			"CGMOORAlertSettingsRequest", "CGMRateAlertSettingsRequest", "BasalIQAlertInfoRequest", "RemindersRequest",
			"TempRateStatusRequest")
		s.request(chrCurrentStatus, "BolusPermissionChangeReasonRequest", params{"bolusId": 7})
		s.cargo(chrCurrentStatus, "PumpFeaturesV2Request", []byte{0})
		s.cargo(chrCurrentStatus, "CommonSoftwareInfoRequest", []byte{1})
		s.cargo(chrCurrentStatus, "CgmSupportPackageStatusRequest", []byte{0})
		s.cargo(chrCurrentStatus, "StreamDataReadinessRequest", []byte{0})
		s.control("SendTipsControlGenericTestRequest", params{"param1": 1, "param2": 2, "param3": 3, "param4": 4, "param5": 5, "param6": 6})
		s.disconnect()
	}},
	{"status_as_started", func(s *script) {
		s.paired()
		s.status("CurrentBatteryV1Request", "CurrentBatteryV2Request")
		s.status(deliveryReads...)
		s.status("ControlIQInfoV1Request", "ControlIQInfoV2Request", "GlobalMaxBolusSettingsRequest",
			"BasalLimitSettingsRequest", "ProfileStatusRequest", "LoadStatusRequest")
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 1})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 1, "segmentIndex": 0})
		// A profile and a segment the pump does not hold: an ErrorResponse.
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 2})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 1, "segmentIndex": 1})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 9, "segmentIndex": 0})
		s.status(notificationReads...)
		for kind := 0; kind <= 6; kind++ {
			s.request(chrCurrentStatus, "ActiveAamBitsRequest", raw(byte(kind)))
		}
		s.history(1)
		s.request(chrCurrentStatus, "HistoryLogRequest", params{"startLog": 0, "numberOfLogs": 0})
		s.disconnect()
	}},
	{"larger_mtu_status", func(s *script) {
		s.at(sessionStart)
		s.connect(185)
		s.key(sessionKey)
		s.status("PumpVersionRequest", "PumpVersionBRequest", "LastBolusStatusV3Request", "CurrentBasalStatusRequest")
		s.control("BolusPermissionRequest", nil)
		s.disconnect()
	}},
	{"unpaired", func(s *script) {
		s.at(sessionStart)
		s.connect(23)
		// What a phone may ask before it has paired.
		s.status("PumpVersionRequest", "PumpVersionBRequest", "BleSoftwareInfoRequest")
		s.cargo(chrCurrentStatus, "CommonSoftwareInfoRequest", []byte{0})
		// Requests faketandem has no handler for are answered by name, paired or not.
		s.status("CGMStatusCRequest", "GetG6TransmitterHardwareInfoRequest", "SecretMenuRequest", "UnknownMobiOpcode110Request")
		s.control("SetRuntimeConfigRequest", params{"config0": 1, "config1": 2})
		s.control("SetConfigurableFeatureRequest", params{"groupIndex": 1, "featureIndex": 2, "featureState": true})
		// And the rest is not.
		s.status("InsulinStatusRequest", "HistoryLogStatusRequest")
		s.control("BolusPermissionRequest", nil)
		s.control("SuspendPumpingRequest", nil)
		s.key(sessionKey)
		s.status("CGMStatusCRequest", "GetG6TransmitterHardwareInfoRequest", "SecretMenuRequest", "UnknownMobiOpcode110Request")
		s.control("SetRuntimeConfigRequest", params{"config0": 1, "config1": 2})
		s.control("SetConfigurableFeatureRequest", params{"groupIndex": 1, "featureIndex": 2, "featureState": true})
		s.control("JoinFSL3Request", params{"bleAddress": "010203040506", "sensorCode": "01020304", "activationTime": "01020304",
			"firmwareVersion": "01020304", "warmupTime": 60, "compressedSerialNumber": "010203040506070809", "nfcUid": "0102030405060708"})
		// A session ends with its connection.
		s.disconnect()
		s.connect(23)
		s.status("InsulinStatusRequest")
		s.disconnect()
	}},
	{"notifications", func(s *script) {
		s.paired()
		// The kinds, as td_note_t numbers them: 1 reminder, 2 alert, 3 alarm, 4 CGM alert, 5 malfunction.
		s.raise(2, 11, 0)
		s.status(notificationReads...)
		s.raise(2, 11, 0) // already standing
		s.raise(1, 3, 0)
		s.raise(4, 20, 0)
		s.status(notificationReads...)
		s.raise(3, 18, 0)
		s.raise(3, 2, 0)
		s.status(notificationReads...)
		s.raise(5, 3, 0x2071)
		s.raise(2, 63, 0)
		s.status(notificationReads...)
		for kind := 0; kind <= 6; kind++ {
			s.request(chrCurrentStatus, "ActiveAamBitsRequest", raw(byte(kind)))
		}
		s.history(8)
		// A malfunction cannot be dismissed, nor a kind or a bit there is none of.
		s.control("DismissNotificationRequest", dismiss(3, 4))
		s.control("DismissNotificationRequest", dismiss(3, 5))
		s.control("DismissNotificationRequest", dismiss(64, 1))
		// One that does not stand is dismissed all the same.
		s.control("DismissNotificationRequest", dismiss(5, 1))
		s.control("DismissNotificationRequest", dismiss(2, 2))
		s.status(notificationReads...)
		s.control("DismissNotificationRequest", dismiss(18, 2))
		s.control("DismissNotificationRequest", dismiss(11, 1))
		s.control("DismissNotificationRequest", dismiss(63, 1))
		s.status(notificationReads...)
		s.control("DismissNotificationRequest", dismiss(3, 0))
		s.control("DismissNotificationRequest", dismiss(20, 3))
		s.status(notificationReads...)
		s.request(chrCurrentStatus, "ActiveAamBitsRequest", raw(9))
		s.history(13)
		// Raised again, it gets a new record.
		s.raise(2, 11, 0)
		s.history(14)
		s.disconnect()
	}},

	// ---- control --------------------------------------------------------------

	{"bolus", func(s *script) {
		s.paired()
		s.control("BolusPermissionRequest", nil)
		// faketandem takes a bolus id for each snapshot too.
		s.status("BolusCalcDataSnapshotRequest")
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", params{"totalVolume": 1000, "bolusID": 3, "bolusTypeBitmask": 1, "foodVolume": 600,
			"correctionVolume": 400, "bolusCarbs": 30, "bolusBG": 150, "bolusIOB": 0})
		s.status(deliveryReads...)
		s.advance(7 * time.Second)
		s.status(deliveryReads...)
		s.status("BolusCalcDataSnapshotRequest")
		// One bolus at a time.
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(500, 9))
		s.advance(12 * time.Second)
		s.status(deliveryReads...)
		s.advance(2 * time.Second)
		s.status(deliveryReads...)
		s.history(2)
		s.control("BolusPermissionReleaseRequest", params{"bolusID": 3})
		s.control("CancelBolusRequest", params{"bolusId": 3})
		s.advance(10 * time.Minute)
		s.status(deliveryReads...)
		s.disconnect()
	}},
	{"bolus_cancelled", func(s *script) {
		s.paired()
		s.control("CancelBolusRequest", params{"bolusId": 1})
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(2350, 1))
		s.advance(13 * time.Second)
		s.status("CurrentBolusStatusRequest")
		s.control("CancelBolusRequest", params{"bolusId": 1})
		s.status(deliveryReads...)
		s.control("CancelBolusRequest", params{"bolusId": 1})
		s.advance(5 * time.Second)
		s.status(deliveryReads...)
		// Cancelled before a tick: nothing went in.
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(700, 2))
		s.control("CancelBolusRequest", params{"bolusId": 2})
		s.status(deliveryReads...)
		// An id given, not granted: the pump's own ids stay ahead of it.
		s.control("InitiateBolusRequest", bolus(50, 40))
		s.advance(3 * time.Second)
		s.control("BolusPermissionRequest", nil)
		s.status(deliveryReads...)
		s.history(6)
		s.disconnect()
	}},
	{"bolus_refused", func(s *script) {
		s.paired()
		// More than the max bolus, and none at all (which gets no answer).
		s.control("InitiateBolusRequest", bolus(25001, 1))
		s.control("InitiateBolusRequest", bolus(0, 1))
		s.control("InitiateBolusRequest", bolus(25000, 1))
		s.status("CurrentBolusStatusRequest")
		s.control("CancelBolusRequest", params{"bolusId": 1})
		s.control("SetMaxBolusLimitRequest", params{"maxBolusMilliunits": 3000})
		s.status("GlobalMaxBolusSettingsRequest")
		s.control("InitiateBolusRequest", bolus(3001, 2))
		s.control("InitiateBolusRequest", bolus(3000, 2))
		s.advance(61 * time.Second)
		s.status(deliveryReads...)
		// A bolus type and ids past a byte and a short.
		s.control("InitiateBolusRequest", raw(cat(u32(100), u16(0xfffe), []byte{0, 0, 0x88}, make([]byte, 28))...))
		s.advance(3 * time.Second)
		s.status(deliveryReads...)
		s.control("BolusPermissionRequest", nil)
		s.control("RemoteBgEntryRequest", params{"bg": 120, "useForCgmCalibration": false, "isAutopopBg": false,
			"pumpTimeSecondsSinceBoot": 100, "bolusId": 1})
		s.control("RemoteCarbEntryRequest", params{"carbs": 30, "pumpTimeSecondsSinceBoot": 100, "bolusId": 1})
		s.history(8)
		s.disconnect()
	}},
	{"temp_rate", func(s *script) {
		s.paired()
		s.control("StopTempRateRequest", nil)
		s.control("SetTempRateRequest", params{"minutes": 30, "percent": 50})
		s.status(deliveryReads...)
		// While one runs another is refused.
		s.control("SetTempRateRequest", params{"minutes": 30, "percent": 150})
		s.advance(100 * time.Second)
		s.status(deliveryReads...)
		s.control("StopTempRateRequest", nil)
		s.status(deliveryReads...)
		s.control("StopTempRateRequest", nil)
		// Outside what a pump takes, and under its least rate: 11% of 0.85 U/hr is 0.0935.
		s.control("SetTempRateRequest", tempRate(14, 100))
		s.control("SetTempRateRequest", tempRate(72*60+1, 100))
		s.control("SetTempRateRequest", tempRate(30, 251))
		s.control("SetTempRateRequest", tempRate(30, 11))
		s.control("SetTempRateRequest", tempRate(30, 12))
		s.status("TempRateRequest", "CurrentBasalStatusRequest")
		s.control("StopTempRateRequest", nil)
		// Zero is a temp rate too; and one runs out.
		s.control("SetTempRateRequest", tempRate(15, 0))
		s.status("TempRateRequest", "CurrentBasalStatusRequest")
		s.advance(15 * time.Minute)
		s.status("TempRateRequest", "CurrentBasalStatusRequest")
		s.advance(time.Second)
		s.status(deliveryReads...)
		s.control("StopTempRateRequest", nil)
		// Above the basal limit.
		s.control("SetMaxBasalLimitRequest", params{"maxHourlyBasalMilliunits": 1000})
		s.status("BasalLimitSettingsRequest")
		s.control("SetTempRateRequest", tempRate(72*60, 118))
		s.control("SetTempRateRequest", tempRate(72*60, 117))
		s.status("TempRateRequest", "CurrentBasalStatusRequest")
		s.advance(40 * time.Second)
		s.status("ControlIQIOBRequest", "NonControlIQIOBRequest")
		s.history(8)
		s.disconnect()
	}},
	{"bad_signature", func(s *script) {
		s.paired()
		other := seq(32, 0x5a)
		// A signed request under a key the pump does not hold is refused with
		// an ErrorResponse and does nothing: no suspend, temp rate or bolus.
		s.requestSignedWith(chrControl, "SuspendPumpingRequest", nil, other)
		s.requestSignedWith(chrControl, "SetTempRateRequest", tempRate(30, 200), other)
		s.requestSignedWith(chrControl, "BolusPermissionRequest", nil, other)
		s.control("BolusPermissionRequest", nil)
		s.requestSignedWith(chrControl, "InitiateBolusRequest", bolus(1000, 1), other)
		s.advance(5 * time.Second)
		s.status(deliveryReads...)
		s.status("HistoryLogStatusRequest")
		// The requests faketandem does not count as signed are taken whatever
		// their signature.
		s.requestSignedWith(chrControl, "SetRuntimeConfigRequest", params{"config0": 1, "config1": 2}, other)
		// Under the session key, the same requests are taken.
		s.control("SuspendPumpingRequest", nil)
		s.status("CurrentBasalStatusRequest", "HistoryLogStatusRequest")
		s.disconnect()
	}},
	{"suspend_resume", func(s *script) {
		s.paired()
		s.control("ResumePumpingRequest", nil)
		s.control("SuspendPumpingRequest", nil)
		s.status(deliveryReads...)
		s.control("SuspendPumpingRequest", nil)
		// No bolus while suspended; a temp rate is taken.
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(1000, 1))
		s.control("SetTempRateRequest", tempRate(30, 200))
		s.status("CurrentBasalStatusRequest", "TempRateRequest")
		s.advance(30 * time.Second)
		s.control("ResumePumpingRequest", nil)
		s.status(deliveryReads...)
		s.control("ResumePumpingRequest", nil)
		// Suspending ends the bolus going in and the temp rate running.
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(3000, 1))
		s.advance(21 * time.Second)
		s.control("SuspendPumpingRequest", nil)
		s.status(deliveryReads...)
		s.advance(4 * time.Second)
		// A resume-pump alarm keeps the pump suspended until it is dismissed.
		s.raise(3, 18, 0)
		s.control("ResumePumpingRequest", nil)
		s.status("CurrentBasalStatusRequest")
		s.control("DismissNotificationRequest", dismiss(18, 2))
		s.raise(3, 23, 0)
		s.control("ResumePumpingRequest", nil)
		s.control("DismissNotificationRequest", dismiss(23, 2))
		s.raise(3, 2, 0)
		s.control("ResumePumpingRequest", nil)
		s.status(deliveryReads...)
		s.raise(3, 18, 0)
		s.control("ResumePumpingRequest", nil)
		s.history(16)
		s.disconnect()
	}},
	{"settings", func(s *script) {
		s.paired()
		s.control("SetMaxBolusLimitRequest", params{"maxBolusMilliunits": 12500})
		s.cargo(chrControl, "SetMaxBasalLimitRequest", u32(70000))
		s.status("GlobalMaxBolusSettingsRequest", "BasalLimitSettingsRequest")
		s.cargo(chrControl, "SetModesRequest", []byte{1})
		s.status("ControlIQInfoV1Request", "ControlIQInfoV2Request")
		s.cargo(chrControl, "SetModesRequest", []byte{0x82})
		s.status("ControlIQInfoV1Request", "ControlIQInfoV2Request")
		// Control-IQ on: insulin on board is counted its way, and no temp rate is taken.
		s.control("ChangeControlIQSettingsRequest", params{"enabled": true, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.status("ControlIQInfoV1Request", "ControlIQInfoV2Request", "ControlIQIOBRequest", "NonControlIQIOBRequest")
		s.control("SetTempRateRequest", tempRate(30, 100))
		s.cargo(chrControl, "ChangeControlIQSettingsRequest", []byte{2, 0, 0, 0, 0, 0})
		s.status("ControlIQInfoV1Request")
		s.control("SetTempRateRequest", tempRate(30, 100))
		s.control("ChangeControlIQSettingsRequest", params{"enabled": true, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.status("ControlIQInfoV1Request", "TempRateRequest")
		// The quick bolus button and the sounds are read back in PumpGlobals, field by field.
		s.control("SetQuickBolusSettingsRequest", params{"enabled": false, "modeRaw": 1, "incrementUnits": 2000, "incrementCarbs": 5000, "changedFieldsRaw": 0})
		s.status("PumpGlobalsRequest")
		for _, changed := range []int{1, 2, 4, 8} {
			s.control("SetQuickBolusSettingsRequest", params{"enabled": false, "modeRaw": 1, "incrementUnits": 2000, "incrementCarbs": 5000, "changedFieldsRaw": changed})
			s.status("PumpGlobalsRequest")
		}
		s.control("SetQuickBolusSettingsRequest", params{"enabled": true, "modeRaw": 0, "incrementUnits": 60000, "incrementCarbs": 1, "changedFieldsRaw": 15})
		s.status("PumpGlobalsRequest")
		for _, changed := range []byte{0, 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80} {
			s.cargo(chrControl, "SetPumpSoundsRequest", []byte{9, 1, 2, 3, 4, 5, 6, 7, changed})
			s.status("PumpGlobalsRequest")
		}
		s.cargo(chrControl, "SetPumpSoundsRequest", []byte{9, 0xff, 0x80, 0x7f, 0, 200, 6, 7, 0xff})
		s.status("PumpGlobalsRequest")
		// A sleep schedule written leaves faketandem unable to answer for the schedules.
		s.status("ControlIQSleepScheduleRequest")
		s.cargo(chrControl, "SetSleepScheduleRequest", []byte{0, 1, 0x3e, 0x68, 0x01, 0xa4, 0x01, 1})
		s.status("ControlIQSleepScheduleRequest")
		s.cargo(chrControl, "SetSensorTypeRequest", []byte{3})
		s.status("CgmStatusV2Request")
		s.history(1)
		s.disconnect()
	}},
	{"profiles", func(s *script) {
		s.paired()
		// A second segment from 09:00 (the session starts at 09:26): in force at once.
		s.control("SetIDPSegmentRequest", segment(1, 0, 1, 540, 1200, 9000, 100, 40))
		s.status("ProfileStatusRequest", "CurrentBasalStatusRequest")
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 1})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 1, "segmentIndex": 1})
		// One from 10:00 is not yet.
		s.control("SetIDPSegmentRequest", segment(1, 0, 1, 600, 500, 9000, 100, 40))
		s.status("ProfileStatusRequest", "CurrentBasalStatusRequest")
		// Refused: a start already taken; the first segment moved off midnight; a segment
		// or a profile there is none of; the first segment deleted; an operation unknown.
		s.control("SetIDPSegmentRequest", segment(1, 0, 1, 540, 700, 9000, 100, 40))
		s.control("SetIDPSegmentRequest", segment(1, 2, 0, 540, 700, 9000, 100, 40))
		s.control("SetIDPSegmentRequest", segment(1, 0, 0, 60, 700, 9000, 100, 40))
		s.control("SetIDPSegmentRequest", segment(1, 3, 0, 700, 700, 9000, 100, 40))
		s.control("SetIDPSegmentRequest", segment(7, 0, 0, 0, 700, 9000, 100, 40))
		s.control("SetIDPSegmentRequest", segment(1, 0, 2, 0, 0, 0, 0, 0))
		s.control("SetIDPSegmentRequest", segment(1, 3, 2, 0, 0, 0, 0, 0))
		s.control("SetIDPSegmentRequest", segment(1, 1, 3, 0, 0, 0, 0, 0))
		// A temp rate follows the profile's rate when that changes under it.
		s.control("SetTempRateRequest", tempRate(60, 50))
		s.status("CurrentBasalStatusRequest")
		s.control("SetIDPSegmentRequest", segment(1, 1, 0, 540, 2000, 8000, 105, 45))
		s.status("CurrentBasalStatusRequest")
		s.control("SetIDPSegmentRequest", segment(1, 0, 0, 0, 400, 8000, 105, 45))
		s.status("CurrentBasalStatusRequest")
		s.control("SetIDPSegmentRequest", segment(1, 1, 2, 0, 0, 0, 0, 0))
		s.status("ProfileStatusRequest", "CurrentBasalStatusRequest")
		for i := 0; i < 3; i++ {
			s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 1, "segmentIndex": i})
		}
		// Seventeen segments are one too many.
		for i := 0; i < 15; i++ {
			s.control("SetIDPSegmentRequest", segment(1, 0, 1, 700+i, 100+i, 9000, 100, 40))
		}
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 1})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 1, "segmentIndex": 15})
		// New profiles: one of its own, copies, and a seventh that is refused.
		s.control("CreateIDPRequest", params{"profileName": "Weekend", "firstSegmentProfileCarbRatio": 11000, "firstSegmentProfileBasalRate": 900,
			"firstSegmentProfileTargetBG": 120, "firstSegmentProfileISF": 60, "profileInsulinDuration": 240, "profileCarbEntry": 0})
		s.control("CreateIDPRequest", params{"profileName": "Sixteen letters!", "sourceIdpId": 1})
		s.control("CreateIDPRequest", params{"profileName": "Copy of none", "sourceIdpId": 9})
		for i := 0; i < 4; i++ {
			s.control("CreateIDPRequest", params{"profileName": "More", "sourceIdpId": 2})
		}
		s.status("ProfileStatusRequest", "CurrentBasalStatusRequest")
		for id := 1; id <= 7; id++ {
			s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": id})
			s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": id, "segmentIndex": 0})
		}
		s.control("SetIDPSegmentRequest", segment(2, 0, 1, 30, 100, 9000, 100, 40))
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 2, "segmentIndex": 1})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 6, "segmentIndex": 1})
		s.status("CurrentBasalStatusRequest")
		s.history(4)
		s.disconnect()
	}},
	{"acknowledged", func(s *script) {
		s.paired()
		for _, name := range []string{"PlaySoundRequest", "DisconnectPumpRequest", "UserInteractionRequest", "ActivateShelfModeRequest",
			"PrimeTubingSuspendRequest", "StopDexcomCGMSensorSessionRequest"} {
			s.control(name, nil)
		}
		s.control("StreamDataPreflightRequest", params{"streamType": 1, "length": 0, "hmac": ""})
		s.control("FactoryResetRequest", params{"key": 1, "serialNumber": 11223344})
		s.control("FactoryResetBRequest", params{"key": 1, "serialNumber": 11223344, "enableShelfMode": false})
		s.control("AdditionalBolusRequest", params{"bolusID": 5})
		s.control("SetPumpAlertSnoozeRequest", params{"snoozeEnabled": true, "snoozeDurationMins": 30})
		s.control("SetAutoOffAlertRequest", params{"enableAutoOff": true, "autoOffDuration": 12, "bitmask": 3})
		s.control("SetBgReminderRequest", params{"reminderType": 1, "enabledBGReminder": true, "reminderThreshold": 70, "reminderMinutes": 15, "bitmask": 7})
		s.control("SetSiteChangeReminderRequest", params{"enable": true, "dayCount": 3, "timeOfDayMinutes": 480, "bitmask": 7})
		s.control("SetMissedMealBolusReminderRequest", params{"reminderIndex": 0, "enabledReminder": true, "startTime": 420, "endTime": 540, "selectedDays": 127, "bitmask": 15})
		s.control("SetLowInsulinAlertRequest", params{"insulinThreshold": 25})
		s.cargo(chrControl, "SetIDPSettingsRequest", []byte{1, 0, 0x2c, 0x01, 1, 1})
		s.control("SetActiveIDPRequest", params{"idpId": 1, "profileIndex": 0})
		s.control("DeleteIDPRequest", params{"idpId": 1, "profileIndex": 0})
		s.control("RenameIDPRequest", params{"idpId": 1, "profileName": "Renamed"})
		s.control("SetDexcomG7PairingCodeRequest", params{"pairingCode": 1234})
		s.control("SetG6TransmitterIdRequest", params{"txId": "80AB12"})
		s.control("StartDexcomG6SensorSessionRequest", params{"sensorCode": 1234})
		s.control("CgmHighLowAlertRequest", params{"alertType": 0, "threshold": 250, "repeatDurationMinutes": 60, "enableAlert": true, "bitmask": 7})
		s.control("CgmRiseFallAlertRequest", params{"alertType": 0, "enable": true, "mgPerDl": 3, "bitmask": 3})
		s.control("CgmOutOfRangeAlertRequest", params{"enable": true, "alertDelay": 20, "bitmask": 3})
		// None of it changed anything.
		s.status("ProfileStatusRequest", "PumpSettingsRequest", "CGMGlucoseAlertSettingsRequest")
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 1})
		s.history(1)
		s.disconnect()
	}},
	{"clock", func(s *script) {
		s.paired()
		s.status("TimeSinceResetRequest")
		// Half an hour on; then to the next day; then back a year; then to the same time.
		pumpTime := int(sessionStart.Unix() - 1199145600)
		s.cargo(chrControl, "ChangeTimeDateRequest", u32(pumpTime+1800))
		s.status("TimeSinceResetRequest", "CurrentBolusStatusRequest")
		s.advance(5 * time.Second)
		s.cargo(chrControl, "ChangeTimeDateRequest", u32(pumpTime+1805+86400))
		s.status("TimeSinceResetRequest")
		s.cargo(chrControl, "ChangeTimeDateRequest", u32(pumpTime-365*86400+77))
		s.status("TimeSinceResetRequest", "ProfileStatusRequest")
		s.cargo(chrControl, "ChangeTimeDateRequest", u32(pumpTime-365*86400+77))
		s.cargo(chrControl, "ChangeTimeDateRequest", []byte{0, 0, 0, 0})
		// What is written from here on is stamped with the pump's new time.
		s.control("BolusPermissionRequest", nil)
		s.control("InitiateBolusRequest", bolus(100, 1))
		s.advance(3 * time.Second)
		s.status("LastBolusStatusV2Request", "CurrentBolusStatusRequest")
		s.history(7)
		s.disconnect()
	}},
	{"wrong_lengths", func(s *script) {
		s.paired()
		// A request is taken only at its message's own length.
		s.cargo(chrCurrentStatus, "InsulinStatusRequest", []byte{0})
		s.cargo(chrCurrentStatus, "ApiVersionRequest", []byte{0, 0})
		s.cargo(chrCurrentStatus, "IDPSettingsRequest", []byte{})
		s.cargo(chrCurrentStatus, "IDPSettingsRequest", []byte{1, 0})
		s.cargo(chrCurrentStatus, "HistoryLogRequest", []byte{1, 0, 0, 0})
		s.cargo(chrCurrentStatus, "ActiveAamBitsRequest", []byte{})
		s.cargo(chrControl, "SuspendPumpingRequest", []byte{1})
		s.cargo(chrControl, "SetTempRateRequest", []byte{0, 0, 0, 0, 0})
		s.cargo(chrControl, "InitiateBolusRequest", make([]byte, 36))
		s.cargo(chrControl, "SetMaxBolusLimitRequest", make([]byte, 26))
		// A signed request without its signature's 24 bytes is as short.
		s.raw(chrControl, "SuspendPumpingRequest unsigned", []byte{0x00, 0x30, 0x9c, 0x30, 0x00, 0x66, 0x0d})
		s.status("CurrentBasalStatusRequest", "TempRateRequest", "GlobalMaxBolusSettingsRequest")
		s.disconnect()
	}},

	// ---- delivery over time, and the history it leaves --------------------------

	{"low_reservoir", func(s *script) {
		s.paired()
		// Basal alone takes it under 20 units, and the pump says so once.
		s.reservoir(20004)
		s.status("InsulinStatusRequest", "AlertStatusRequest")
		s.advance(20 * time.Second)
		s.status("InsulinStatusRequest", "AlertStatusRequest", "HighestAamRequest")
		s.advance(5 * time.Second)
		// Filled and low again with the alert still standing: no second alert, but the level is told.
		s.reservoir(150000)
		s.advance(2 * time.Second)
		s.reservoir(19999)
		s.advance(2 * time.Second)
		s.control("DismissNotificationRequest", dismiss(0, 1))
		s.advance(2 * time.Second)
		s.reservoir(25000)
		s.advance(time.Second)
		s.reservoir(3)
		s.advance(time.Second)
		s.status("InsulinStatusRequest", "AlertStatusRequest")
		// A bolus of more than is left empties it.
		s.reservoir(310)
		s.control("InitiateBolusRequest", bolus(1000, 1))
		s.advance(21 * time.Second)
		s.status("InsulinStatusRequest", "LastBolusStatusV2Request", "ControlIQIOBRequest")
		s.advance(3 * time.Second)
		s.history(6)
		s.disconnect()
	}},
	{"low_battery", func(s *script) {
		s.paired()
		// A percent drains in 6048 seconds: a week from full to empty.
		s.battery(20)
		s.jump(100*time.Minute, time.Minute)
		s.advance(47 * time.Second)
		s.status("CurrentBatteryV1Request", "CurrentBatteryV2Request", "AlertStatusRequest")
		s.advance(2 * time.Second)
		s.status("CurrentBatteryV1Request", "CurrentBatteryV2Request", "AlertStatusRequest")
		s.battery(9)
		s.advance(2 * time.Second)
		s.battery(60)
		s.advance(2 * time.Second)
		s.battery(5)
		s.advance(2 * time.Second)
		s.control("DismissNotificationRequest", dismiss(2, 1))
		s.battery(100)
		s.advance(time.Second)
		s.battery(0)
		s.advance(2 * time.Second)
		s.status("CurrentBatteryV2Request", "AlertStatusRequest")
		s.history(3)
		s.disconnect()
	}},
	{"insulin_on_board", func(s *script) {
		s.paired()
		iob := []string{"ControlIQIOBRequest", "NonControlIQIOBRequest", "BolusCalcDataSnapshotRequest"}
		s.control("InitiateBolusRequest", bolus(2000, 1))
		s.advance(41 * time.Second)
		s.status(iob...)
		s.jump(time.Hour, 10*time.Minute)
		s.control("InitiateBolusRequest", bolus(1330, 2))
		s.advance(10 * time.Second)
		s.control("CancelBolusRequest", params{"bolusId": 2})
		s.status(iob...)
		// A temp rate above the profile's, and one of nothing, are insulin on board only to Control-IQ.
		s.control("SetTempRateRequest", tempRate(60, 250))
		s.jump(time.Hour, 5*time.Minute)
		s.status(iob...)
		s.control("ChangeControlIQSettingsRequest", params{"enabled": true, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.status(iob...)
		s.jump(time.Second, time.Second)
		s.status("TempRateRequest", "CurrentBasalStatusRequest")
		s.control("ChangeControlIQSettingsRequest", params{"enabled": false, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.control("StopTempRateRequest", nil)
		s.control("SetTempRateRequest", tempRate(120, 0))
		s.control("ChangeControlIQSettingsRequest", params{"enabled": true, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.jump(2*time.Hour, 20*time.Minute)
		s.status(iob...)
		s.control("SuspendPumpingRequest", nil)
		s.jump(40*time.Minute, 4*time.Minute)
		s.status(iob...)
		s.control("ResumePumpingRequest", nil)
		// The first bolus has acted after five hours, and is out of Control-IQ's count after six.
		s.jump(19*time.Minute, time.Minute)
		s.status(iob...)
		s.jump(time.Minute, 20*time.Second)
		s.status(iob...)
		s.control("ChangeControlIQSettingsRequest", params{"enabled": false, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.status(iob...)
		s.jump(time.Hour, 15*time.Minute)
		s.status(iob...)
		s.jump(time.Minute, 30*time.Second)
		s.status(iob...)
		s.jump(4*time.Hour, 30*time.Minute)
		s.status(iob...)
		s.status(deliveryReads...)
		s.history(12)
		s.disconnect()
	}},
	{"while_away", func(s *script) {
		s.paired()
		// Told of nothing it has not subscribed to, the phone still gets its answers.
		s.subscribe(chrQualifyingEvents, false)
		s.control("InitiateBolusRequest", bolus(300, 1))
		s.control("SuspendPumpingRequest", nil)
		s.control("ResumePumpingRequest", nil)
		s.subscribe(chrQualifyingEvents, true)
		s.subscribe(chrControl, false)
		s.control("InitiateBolusRequest", bolus(300, 2))
		s.subscribe(chrControl, true)
		s.status("CurrentBolusStatusRequest")
		// The pump goes on delivering with no phone there.
		s.disconnect()
		s.reservoir(20001)
		s.advance(10 * time.Second)
		s.connect(23)
		s.advance(2 * time.Second)
		s.key(sessionKey)
		s.status(deliveryReads...)
		s.status("AlertStatusRequest")
		s.history(6)
		s.subscribe(chrHistoryLog, false)
		s.history(6)
		s.disconnect()
	}},
	{"basal_cycle", func(s *script) {
		s.paired()
		// Turned on, the cycle writes its first BasalDelivery record at once, and one every five
		// minutes; the day's total grows 10 seconds after each, and a DailyBasal record follows at 90.
		s.basalCycle(true)
		s.history(1)
		s.advance(90 * time.Second)
		s.status("InsulinStatusRequest")
		s.history(2)
		s.advance(211 * time.Second)
		s.history(4)
		// A temp rate is delivered from the next boundary.
		s.control("SetTempRateRequest", tempRate(15, 150))
		s.advance(5 * time.Minute)
		s.status(deliveryReads...)
		s.history(8)
		// Suspended across a boundary: a cycle of nothing, and a new one at the resume.
		s.control("SuspendPumpingRequest", nil)
		s.advance(5 * time.Minute)
		s.control("ResumePumpingRequest", nil)
		s.history(14)
		// Suspended and resumed inside one cycle: no new one.
		s.advance(100 * time.Second)
		s.control("SuspendPumpingRequest", nil)
		s.advance(20 * time.Second)
		s.control("ResumePumpingRequest", nil)
		s.advance(200 * time.Second)
		s.history(22)
		// A temp rate runs out between two ticks' boundaries; Control-IQ on ends one.
		s.control("SetTempRateRequest", tempRate(15, 50))
		s.advance(15*time.Minute + 2*time.Second)
		s.status("TempRateRequest", "ControlIQIOBRequest")
		s.control("SetTempRateRequest", tempRate(30, 0))
		s.advance(30 * time.Second)
		s.control("ChangeControlIQSettingsRequest", params{"enabled": true, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.status("TempRateRequest", "ControlIQIOBRequest")
		s.advance(5 * time.Minute)
		s.control("SuspendPumpingRequest", nil)
		s.control("ResumePumpingRequest", nil)
		s.control("ChangeControlIQSettingsRequest", params{"enabled": false, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.control("ChangeControlIQSettingsRequest", params{"enabled": false, "weightLbs": 150, "totalDailyInsulinUnits": 55})
		s.history(48)
		s.basalCycle(false)
		s.advance(6 * time.Minute)
		s.history(50)
		s.disconnect()
	}},
	{"basal_cycle_profile", func(s *script) {
		s.paired()
		s.basalCycle(true)
		// The session starts at 09:26:53. A segment from 09:30 comes into force at the first tick
		// past it, and is in the record of the boundary after; one from 09:00 is in force at once.
		s.control("SetIDPSegmentRequest", segment(1, 0, 1, 570, 1500, 9000, 100, 40))
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest")
		s.control("SetTempRateRequest", tempRate(30, 20))
		s.advance(187 * time.Second)
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest")
		s.advance(time.Second)
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest")
		s.advance(2 * time.Minute)
		s.control("SetIDPSegmentRequest", segment(1, 0, 1, 540, 3000, 9000, 100, 40))
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest")
		s.control("SetIDPSegmentRequest", segment(1, 1, 2, 0, 0, 0, 0, 0))
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest")
		s.control("CreateIDPRequest", params{"profileName": "Copy", "sourceIdpId": 1})
		s.advance(4 * time.Minute)
		// Past midnight on the pump's clock the day's total starts again.
		pumpTime := int(s.now.Unix() - 1199145600)
		s.cargo(chrControl, "ChangeTimeDateRequest", u32(pumpTime-pumpTime%86400+86400-200))
		s.advance(11 * time.Minute)
		s.status("CurrentBasalStatusRequest", "ProfileStatusRequest", "InsulinStatusRequest")
		// A bolus and its records among the cycle's.
		s.control("InitiateBolusRequest", bolus(500, 1))
		s.advance(11 * time.Second)
		s.history(40)
		s.disconnect()
	}},

	// ---- the cartridge: only what faketandem does without a timer of its own ------

	{"fill_tubing_untimed", func(s *script) {
		s.paired()
		s.status("LoadStatusRequest")
		// Not while delivering: change cartridge mode, nor a cannula fill.
		s.control("EnterChangeCartridgeModeRequest", nil)
		s.control("FillCannulaRequest", params{"primeSizeMilliUnits": 300})
		s.control("ExitChangeCartridgeModeRequest", nil)
		s.control("ExitFillTubingModeRequest", nil)
		// Fill tubing mode, entered and left with the button never pressed.
		s.control("EnterFillTubingModeRequest", nil)
		s.status("LoadStatusRequest")
		s.control("EnterFillTubingModeRequest", nil)
		s.control("SuspendPumpingRequest", nil)
		s.control("EnterChangeCartridgeModeRequest", nil)
		s.control("FillCannulaRequest", params{"primeSizeMilliUnits": 300})
		s.control("ExitChangeCartridgeModeRequest", nil)
		s.control("ExitFillTubingModeRequest", nil)
		s.status("LoadStatusRequest", "InsulinStatusRequest")
		s.cargo(chrControl, "FillCannulaRequest", u16(0))
		s.control("ResumePumpingRequest", nil)
		s.history(2)
		s.disconnect()
	}},
	{"odd_requests", func(s *script) {
		s.paired()
		// Messages only a pump sends, sent to it: these get no answer. (faketandem answers
		// most other responses sent as requests with a response of no cargo; the C pump
		// answers none, so none are scripted.)
		s.cargo(chrCurrentStatus, "ErrorResponse", []byte{1, 2})
		s.cargo(chrControlStream, "FillTubingStateStreamResponse", []byte{1})
		s.cargo(chrHistoryLog, "HistoryLogStreamResponse", cat([]byte{1, 1}, make([]byte, 26)))
		s.status("CurrentBasalStatusRequest")
		// History asked for in every shape.
		s.control("SuspendPumpingRequest", nil)
		s.control("ResumePumpingRequest", nil)
		s.control("SuspendPumpingRequest", nil)
		s.control("ResumePumpingRequest", nil)
		for _, rq := range [][2]int{{4, 255}, {4, 0x80}, {2, 1}, {3, 2}, {9, 3}, {0xffffffff, 255}, {5, 1}, {6, 255}} {
			s.cargo(chrCurrentStatus, "HistoryLogRequest", cat(u32(rq[0]), []byte{byte(rq[1])}))
		}
		// A profile's name of 17 letters is one more than IDPSettingsResponse has room for.
		s.cargo(chrControl, "CreateIDPRequest", cat([]byte("Seventeen letters"), u32(10000), u16(0), u16(1000), u16(110), u16(50), u16(300), []byte{0, 0, 0xff, 1}))
		s.status("ProfileStatusRequest")
		s.request(chrCurrentStatus, "IDPSettingsRequest", params{"idpId": 2})
		s.request(chrCurrentStatus, "IDPSegmentRequest", params{"idpId": 2, "segmentIndex": 0})
		s.disconnect()
	}},
	{"between_seconds", func(s *script) {
		s.paired()
		// Ticks do not fall on the second, nor requests on a tick.
		tick := func(d time.Duration) {
			s.at(s.now.Add(d))
			s.record(step{kind: 'K', events: s.p.tick()})
		}
		tick(250 * time.Millisecond)
		s.at(s.now.Add(133 * time.Millisecond))
		s.control("InitiateBolusRequest", bolus(1000, 1))
		for i := 0; i < 7; i++ {
			tick(999 * time.Millisecond)
		}
		s.status("CurrentBolusStatusRequest", "ControlIQIOBRequest", "TimeSinceResetRequest", "InsulinStatusRequest")
		tick(1 * time.Millisecond)
		s.at(s.now.Add(500 * time.Millisecond))
		s.control("CancelBolusRequest", params{"bolusId": 1})
		s.status(deliveryReads...)
		s.control("InitiateBolusRequest", bolus(777, 2))
		for i := 0; i < 16; i++ {
			tick(1001 * time.Millisecond)
		}
		s.status(deliveryReads...)
		s.control("SetTempRateRequest", tempRate(15, 137))
		tick(617 * time.Millisecond)
		s.status("TempRateRequest")
		for i := 0; i < 30; i++ {
			tick(29973 * time.Millisecond)
		}
		s.status(deliveryReads...)
		tick(1 * time.Millisecond)
		tick(826 * time.Millisecond)
		tick(1 * time.Millisecond)
		s.status(deliveryReads...)
		s.control("SetTempRateRequest", tempRate(45, 63))
		tick(59999 * time.Millisecond)
		s.control("StopTempRateRequest", nil)
		s.control("SetTempRateRequest", tempRate(45, 63))
		tick(60001 * time.Millisecond)
		s.control("SuspendPumpingRequest", nil)
		s.basalCycle(true)
		tick(10001 * time.Millisecond)
		tick(80001 * time.Millisecond)
		s.control("ResumePumpingRequest", nil)
		tick(299999 * time.Millisecond)
		s.status(deliveryReads...)
		s.history(16)
		s.disconnect()
	}},
}
