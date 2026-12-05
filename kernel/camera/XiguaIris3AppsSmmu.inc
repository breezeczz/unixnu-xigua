/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Included by the existing xigua APPS SMMU owner after its transaction
 * implementations. Iris3 uses two exact, independent stream leases. */
#include "XiguaIris3AppsSmmu.h"

static constexpr unsigned iris_dma_base = 4;
static constexpr unsigned iris_clients[] = {6, 7};
static constexpr uint16_t iris_sids[] = {0x1940, 0x1947};

extern "C" int xigua_apps_smmu_reserve_iris3(XiguaAppsSmmuResource routes[XiguaIris3RouteCount])
{
    if (!routes)
        return EINVAL;
    routes[0] = {};
    routes[1] = {};
    if (apps_iris3_option() != 1)
        return EACCES;
    int error = apps_enter();
    if (error)
        return error;
    error = apps_open();
    if (!error && (!apps_controller.required || apps_controller.settled != apps_controller.required ||
        apps_controller.running))
        error = EAGAIN;
    uint32_t handles[XiguaIris3RouteCount] = {};
    for (unsigned role = 0; !error && role < XiguaIris3RouteCount; ++role) {
        for (unsigned i = 0; i < apps_controller.count; ++i) {
            const auto &lease = apps_controller.leases[i];
            if (lease.client != iris_clients[role])
                continue;
            const bool reusable = lease.state == QcomSmmuLeaseReserved ||
                (lease.state == QcomSmmuLeaseDormant && lease.route_mode == 2);
            if (!reusable || lease.sid != iris_sids[role])
                error = EBUSY;
            else
                handles[role] = lease.handle;
            break;
        }
        if (!error && !handles[role])
            error = qcom_smmu_lease_reserve(&apps_io, &apps_controller,
                iris_clients[role], iris_sids[role], &handles[role]);
    }
    QcomSmmuLease leases[XiguaIris3RouteCount] = {};
    if (!error)
        error = qcom_smmu_lease_check_pair(&apps_io, &apps_controller, iris_clients, handles, leases);
    if (!error && (leases[0].sid != iris_sids[0] || leases[1].sid != iris_sids[1]))
        error = EAUTH;
    if (!error)
        for (unsigned role = 0; role < XiguaIris3RouteCount; ++role)
            routes[role] = apps_resource(leases[role]);
    apps_leave();
    return error;
}

extern "C" int xigua_apps_smmu_check_iris3(const uint32_t handles[XiguaIris3RouteCount],
    XiguaAppsSmmuResource routes[XiguaIris3RouteCount], unsigned active)
{
    if (!handles || !routes || active > 1)
        return EINVAL;
    routes[0] = {};
    routes[1] = {};
    if (apps_iris3_option() != 1)
        return EACCES;
    int error = apps_enter();
    if (error)
        return error;
    error = apps_open();
    QcomSmmuLease leases[XiguaIris3RouteCount] = {};
    if (!error)
        error = active ? qcom_smmu_lease_check_active_pair(&apps_io, &apps_controller, iris_clients, handles, leases) :
            qcom_smmu_lease_check_pair(&apps_io, &apps_controller, iris_clients, handles, leases);
    if (!error && (leases[0].sid != iris_sids[0] || leases[1].sid != iris_sids[1]))
        error = EAUTH;
    if (!error)
        for (unsigned role = 0; role < XiguaIris3RouteCount; ++role)
            routes[role] = apps_resource(leases[role]);
    apps_leave();
    return error;
}

extern "C" int xigua_apps_smmu_program_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    XiguaAppsSmmuContextResult *result)
{
    return apps_dma_transaction(role < XiguaIris3RouteCount ? iris_dma_base + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, result, 0);
}

extern "C" int xigua_apps_smmu_disable_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    XiguaAppsSmmuContextResult *result)
{
    return apps_dma_transaction(role < XiguaIris3RouteCount ? iris_dma_base + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, result, 1);
}

extern "C" int xigua_apps_smmu_stream_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    ArmSmmu4KStreamState *stream, XiguaAppsSmmuStreamResult *result, unsigned faulting)
{
    return apps_stream_dma(role < XiguaIris3RouteCount ? iris_dma_base + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, stream, result, faulting);
}
