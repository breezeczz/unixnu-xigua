/* Xigua: exact captured DT (qcom,gpu-pwrlevels-0/1 + qcom,bus-table-ddr),
 * full 8-OPP table (220..680 MHz) matching SM8550 Adreno 740 common SKU policy. */
#include <stdint.h>
#define SHENG_GMU_VOTES_CHIP_ID 0x43050a01u
typedef struct {uint64_t hz;uint32_t level,kbps,acd_present,acd;} ShengGmuOpp;
#define SHENG_GPU_OPPS 9u
static const ShengGmuOpp sheng_gpu_opps[]={
{0,0,0,0,0},
{220000000,52,2136718,1,3224330237u},
{295000000,56,6074218,1,3761070077u},
{348000000,60,6074218,1,3760939005u},
{401000000,64,6074218,1,3223994365u},
{475000000,80,6074218,1,3760742397u},
{550000000,128,6074218,1,3760742397u},
{615000000,144,10687500,1,2821677053u},
{680000000,192,16500000,1,2284740605u},
};
#define SHENG_GMU_OPPS 3u
static const ShengGmuOpp sheng_gmu_opps[]={
{0,0,0,0,0},
{220000000,64,0,0,0},
{550000000,128,0,0,0},
};
#define SHENG_GPU_BANDWIDTHS 5u
static const uint32_t sheng_gpu_bandwidths[]={0,2136718,6074218,10687500,16500000};
static const AdrenoHfiBcm sheng_bcm_policy[3]={
{.buswidth=16,.fixed=0,.perfmode=0,.perfmode_kbps=0},
{.buswidth=4,.fixed=0,.perfmode=0,.perfmode_kbps=0},
{.buswidth=0,.fixed=1,.perfmode=8,.perfmode_kbps=16500000},
};
