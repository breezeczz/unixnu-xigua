/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Included by the Apps SMMU owner. Coordinates Audio, Wi-Fi, IPA, and BT routes. */
namespace {
constexpr unsigned kWifiClient = 1;
constexpr unsigned kWifiLeaseBit = 1u << kWifiClient;
uint32_t wifiHandleForAudio;
bool audioRoutesInstalled;
uint32_t ipaHandlesForAudio[2];

int verifyAudioIpaRoutes(const uint32_t handles[2])
{
    const unsigned clients[] = {2, 3};
    QcomSmmuLease leases[2] = {};
    const int result = qcom_smmu_lease_check_active_pair(
        &apps_io, &apps_controller, clients, handles, leases);
    if (result) return EIO;
    return leases[0].sid == 0x4a0 && leases[1].sid == 0x4a2 ? 0 : EIO;
}

int findAudioIpaRoutes(uint32_t handles[2])
{
    for (unsigned i = 0; i < apps_controller.count; ++i) {
        const QcomSmmuLease &lease = apps_controller.leases[i];
        if (lease.client == 2 || lease.client == 3) {
            if (lease.state != QcomSmmuLeaseStreamActive) return EAGAIN;
            handles[lease.client - 2] = lease.handle;
        }
    }
    if (!handles[0] || !handles[1]) return EAGAIN;
    return verifyAudioIpaRoutes(handles);
}

int verifyAudioWifiRoute(uint32_t handle)
{
    QcomSmmuLease wifi = {};
    const int result = qcom_smmu_lease_check(&apps_io, &apps_controller, kWifiClient, handle, &wifi);
    return !result && wifi.sid == 0x1401 && wifi.state == QcomSmmuLeaseLegacyActive ? 0 : EIO;
}
}

extern "C" int xigua_apps_smmu_audio_cellular_ready(void)
{
    uint32_t handles[2] = {};
    const int lock_error = apps_enter();
    if (lock_error) return lock_error;
    int result = apps_open();
    if (!result) result = findAudioIpaRoutes(handles);
    apps_leave();
    return result;
}

extern "C" int xigua_apps_smmu_audio_begin(void)
{
    DTEntry chosen;
    const void *data = nullptr;
    unsigned length = 0;
    uint32_t stage = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-audio-stage", &data, &length) != kSuccess ||
        !data || length != sizeof(stage)) return EACCES;
    memcpy(&stage, data, sizeof(stage));
    if (stage < 4 || stage > 8) return EACCES;
    const bool cellular =
        SecureDTGetProperty(chosen, "xigua27-modem-stage", &data, &length) == kSuccess;
    if (cellular) {
        uint32_t modem_stage = 0;
        if (!data || length != sizeof(modem_stage)) return EINVAL;
        memcpy(&modem_stage, data, sizeof(modem_stage));
        if (modem_stage != 5 || stage < 7 || apps_option() != 1) return EACCES;
    }

    const int combined = apps_audio_wifi_option();
    const bool wifi = SecureDTGetProperty(chosen, "xigua27-wifi-probe", &data, &length) == kSuccess;
    if (combined < 0 || wifi != (combined == 1) || (wifi && stage < 7) ||
        (cellular && !wifi)) return EACCES;

    int result = apps_enter();
    if (result) return result;
    if (apps_controller.running || apps_controller.poisoned) result = EBUSY;
    if (!result) result = apps_open();
    if (!result && wifi) {
        if (apps_controller.required != kWifiLeaseBit || apps_controller.settled != kWifiLeaseBit ||
            apps_controller.count < (cellular ? 3u : 1u)) {
            result = EBUSY;
        } else {
            const uint32_t handle = apps_controller.leases[0].handle;
            result = verifyAudioWifiRoute(handle);
            if (!result) wifiHandleForAudio = handle;
        }
    } else if (!result && (apps_controller.required || apps_controller.count)) {
        result = EBUSY;
    }
    if (!result && cellular) result = findAudioIpaRoutes(ipaHandlesForAudio);
    if (result) {
        wifiHandleForAudio = 0;
        ipaHandlesForAudio[0] = ipaHandlesForAudio[1] = 0;
        apps_leave();
    }
    return result;
}

extern "C" int xigua_apps_smmu_audio_finish(bool changed, bool verified)
{
    if (!apps_locked(nullptr)) return EBUSY;
    int result = wifiHandleForAudio ? verifyAudioWifiRoute(wifiHandleForAudio) : 0;
    if (!result && ipaHandlesForAudio[0]) result = verifyAudioIpaRoutes(ipaHandlesForAudio);
    wifiHandleForAudio = 0;
    ipaHandlesForAudio[0] = ipaHandlesForAudio[1] = 0;
    if (changed) {
        audioRoutesInstalled = true;
        if (!verified || result) apps_controller.poisoned = 1;
    }
    apps_leave();
    return result;
}
