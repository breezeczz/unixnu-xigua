/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Fixed UI key pulse. The HID owner serializes both reports with its physical
// input producer. There is no GPIO, PMIC, charging or persistent policy write.
extern "C" __attribute__((minsize,noinline)) int xigua27_desktop_power_test(void)
{
    const int admitted=xigua27_desktop_test_admission();
    if(admitted)return admitted;
    DTEntry chosen;
    if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)!=kSuccess||
       !chosenEquals(chosen,"xigua27-desktop-usb-power",1))return ENOTSUP;
    const IOReturn down=native_hid_power_test_report(retainedPowerKey,true);
    IOSleep(100);
    // Release is attempted even if press completion was ambiguous.
    IOReturn up=native_hid_power_test_report(retainedPowerKey,false);
    for(unsigned retry=0;up&&retry<2;++retry){
        IOSleep(10);up=native_hid_power_test_report(retainedPowerKey,false);
    }
    IOLog("XIGUA27 UI-POWER: pulse_ms=100 press=0x%x release=0x%x\n",unsigned(down),unsigned(up));
    return !down&&!up?0:EIO;
}
