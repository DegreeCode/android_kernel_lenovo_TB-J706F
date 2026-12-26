# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the ROW temperature path from a kernel source root.

This test can also be run against the pre-fix tree by specifying the
absolute path to this script while in that tree. It compiles only a
temporary host program, replacing hardware I/O and vote destinations.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if not __debug__:
    sys.exit("Run without Python optimization")

root=Path('drivers/power/supply/qcom')
src=(root/'smb5-lib.c').read_text()
adc=Path('drivers/iio/adc/qcom-spmi-adc5.c').read_text()
cp=(root/'smb1390-charger-psy.c').read_text()
iio=Path('drivers/iio/inkern.c').read_text()
def fn(s, signature):
    start=s.index(signature+'(')
    return '\n'+s[start:s.index('\n}',start)+2]+'\n'
assert re.search(r'(?m)^#define\s+IIO_VAL_INT\s+1\s*$',Path('include/linux/iio/types.h').read_text())
code=r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
enum iio_chan_info_enum {IIO_CHAN_INFO_RAW,IIO_CHAN_INFO_PROCESSED};
enum {IIO_TEMP,IIO_VOLTAGE,IIO_POWER,IIO_VAL_INT=1,IIO_VAL_INT_MULTIPLE=5,SCALE_HW_CALIB_DEFAULT,VADC_DEF_VBAT_PRESCALING=0};
#define INDIO_MAX_RAW_ELEMENTS 8
#define iio_priv(d) (&(d)->adc)
struct iio_chan_spec {int address,type;};
struct adc_channel_prop {int scale_fn_type,prescale,lut_index;};
struct adc_chip {struct adc_channel_prop chan_props[1];int data,status,mC;};
struct iio_dev;
struct iio_info {
 int (*read_raw)(struct iio_dev *,const struct iio_chan_spec *,int *,int *,long);
 int (*read_raw_multi)(struct iio_dev *,const struct iio_chan_spec *,int,int*,int*,long);
};
struct iio_dev {struct adc_chip adc;int info_exist_lock;const struct iio_info *info;};
struct iio_channel {struct iio_dev *indio_dev;const struct iio_chan_spec *channel;};
#define mutex_lock(x) do{assert(!*(x));++*(x);}while(0)
#define mutex_unlock(x) do{assert(*(x)==1);--*(x);}while(0)
#define iio_channel_has_info(c,i) ((i)==IIO_CHAN_INFO_PROCESSED)
#define iio_convert_raw_to_processed_unlocked(c,x,p,t) (-EIO)
static int adc_prescale_ratios[1];
static int mc;
static int adc_do_conversion(struct adc_chip *a,struct adc_channel_prop *prop,
  const struct iio_chan_spec *chan,u16 *v,u16 *c){
 *v=1;*c=0;mc=a->mC;return a->status;
}
static int qcom_vadc_hw_scale(int type,int *pre,int data,int idx,u16 code,int *val){
 *val=mc;return 0;
}
"""
code+=fn(adc,'static int adc_read_raw')
code+=fn(iio,'static int iio_channel_read')
code+=fn(iio,'int iio_read_channel_processed')
code+=r"""
struct smb1390 {
 bool enabled;
 int die_chan_lock;
 struct {struct iio_channel *die_temp_chan;} iio;
};
#define SMB_PIN_EN 1
#define pr_err(...) ((void)0)
static int smb1390_get_cp_en_status(struct smb1390 *cp,int pin,bool *en){
 *en=cp->enabled;return 0;
}
union power_supply_propval {int intval;};
"""
code+=fn(cp,'static int smb1390_get_die_temp')
code+=r"""
#define smblib_err(...) ((void)0)
#define smblib_dbg(...) ((void)0)
#define container_of(p,t,f) ((t *)((char *)(p)-offsetof(t,f)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x)=(v))
#define DIV_FACTOR_DECIDEGC 100
#define HZ 100
enum power_supply_property { POWER_SUPPLY_PROP_CP_DIE_TEMP,POWER_SUPPLY_PROP_CP_ENABLE,POWER_SUPPLY_PROP_CHARGER_TEMP };
enum {SW_THERM_REGULATION_WA=1, PEARL_POWER_WA=2, POWER_SUPPLY_CHARGER_SEC_CP,POWER_SUPPLY_CHARGER_SEC_PL,
 TEMP_BELOW_RANGE,TEMP_SHUT_DOWN,TEMP_SHUT_DOWN_SMB,TEMP_ALERT_LEVEL,TEMP_ABOVE_RANGE,TEMP_WITHIN_RANGE};
#define SW_THERM_REGULATION_VOTER "SW_THERM_REGULATION"
#define SNARL_BARK_BITE_WD_CFG_REG 0x1653
#define SNARL_WDOG_TIMEOUT_MASK 7
#define SNARL_WDOG_TMOUT_62P5MS 0
#define SNARL_WDOG_TMOUT_8S 7
#define SNARL_WDOG_TMOUT_1S 4
#define system_wq 0
struct work_struct {int pending;};
struct delayed_work {struct work_struct work;};
#define mod_delayed_work(q,w,d) ((w)->work.pending=1)
#define schedule_delayed_work(w,d) ((w)->work.pending=1)
#define cancel_delayed_work_sync(w) ((w)->work.pending=0)
struct votable {bool set; int fault;};
struct smb_charger {
 int wa_flags,sec_chg_selected,die_temp,skin_temp,smb_temp,connector_temp,thermal_status;
 struct {struct iio_channel *die_temp_chan,*connector_temp_chan,*skin_temp_chan;} iio;
 struct {struct smb1390 *psy;} pl;
 struct smb1390 *cp_psy;
 struct votable *smb_override_votable,*usb_icl_votable,*cp_disable_votable,
   *pl_disable_votable,*dc_suspend_votable,*awake_votable;
 struct delayed_work thermal_regulation_work;
 bool thermal_regulation_active,thermal_primed;
 int die_rc,conn_rc,pump_rc;
};
static int pump_rc,wd;
static int power_supply_get_property(struct smb1390 *p,enum power_supply_property prop,union power_supply_propval *val){
 if(prop==POWER_SUPPLY_PROP_CP_ENABLE){val->intval=p->enabled;return 0;}
 if(prop==POWER_SUPPLY_PROP_CP_DIE_TEMP)return pump_rc=smb1390_get_die_temp(p,val);
 return -EINVAL;
}
#define is_cp_available(c) (!!(c)->cp_psy)
#define find_votable(n) NULL
#define is_client_vote_enabled(v,s) ((void)(s),(v)->set)
static int vote(struct votable *v,const char *s,bool enable,int val){
 assert(!strcmp(s,SW_THERM_REGULATION_VOTER));if(v->fault)return v->fault;
 v->set=enable;return 0;
}
static int smblib_vote_icl_limit(struct smb_charger *c,const char *s,bool enable,int val){
 assert(val==0);return vote(c->usb_icl_votable,s,enable,val);
}
static int smblib_masked_write(struct smb_charger *c,int reg,int mask,int v){
 assert(reg==0x1653);wd=v;return 0;
}
#define DEFINE_MUTEX(x) int x
#define scnprintf snprintf
#include <sys/types.h>
"""
code+=fn(src,'int smblib_read_iio_channel')
start='struct smb5_thermal_report {' if 'struct smb5_thermal_report {' in src else 'static int smblib_set_sw_thermal_regulation('
code+=src[src.index(start):src.index('/*******************\n * DC PSY GETTERS')]
code+=fn(src,'static void smblib_thermal_regulation_work')
code+=r"""
static struct iio_info info={.read_raw=adc_read_raw};
static const struct iio_chan_spec spec={.type=IIO_TEMP};
static struct iio_dev die={.info=&info},conn={.info=&info},pump={.info=&info};
static struct iio_channel d={&die,&spec},c={&conn,&spec},p={&pump,&spec};
static struct smb1390 cp={.enabled=true,.iio={&p}};
static struct votable usb,dc,sec,cp_disable,pl,awake;
static struct smb_charger chg={
 .wa_flags=PEARL_POWER_WA|SW_THERM_REGULATION_WA,.cp_psy=&cp,
 .sec_chg_selected=POWER_SUPPLY_CHARGER_SEC_CP,.iio={&d,&c,NULL},
 .smb_override_votable=&sec,.usb_icl_votable=&usb,.dc_suspend_votable=&dc,
 .cp_disable_votable=&cp_disable,.pl_disable_votable=&pl,.awake_votable=&awake
};
static int errors;
#define EXPECT(v) do{if(!(v)){printf("FAIL %s at %d\n",#v,__LINE__);errors++;}}while(0)
static void tick(const char *label,int temp,int err,int cached,bool stop,bool retry,int watchdog){
 int val=0;
 conn.adc.mC=temp*100;conn.adc.status=err;
 int adc_rc=iio_read_channel_processed(&c,&val);
 assert(adc_rc==(err?err:1));
 if(!err)assert(val==temp*100);
 chg.thermal_regulation_work.work.pending=0;
 awake.set=1;
 smblib_thermal_regulation_work(&chg.thermal_regulation_work.work);
 printf("%s ADC=%d sample=%d cached=%d die=%d cp_rc=%d cp=%d USB_stop=%d DC_stop=%d pump_stop=%d retry=%d awake=%d watchdog=%d\n",
 label,adc_rc,val/100,chg.connector_temp,chg.die_temp,pump_rc,chg.smb_temp,usb.set,dc.set,cp_disable.set,
 chg.thermal_regulation_work.work.pending,awake.set,wd);
 EXPECT(chg.connector_temp==cached);
 EXPECT(usb.set==stop && dc.set==stop && sec.set==stop && pl.set==stop && cp_disable.set==stop);
 EXPECT(chg.thermal_regulation_work.work.pending==retry && awake.set==retry);
 EXPECT(wd==watchdog);
}
int main(void){
 die.adc.mC=31000;pump.adc.mC=33000;
 assert(smblib_set_sw_thermal_regulation(&chg,true)==0);
 assert(awake.set && chg.thermal_regulation_work.work.pending);
 tick("normal",250,0,250,false,false,7);
 EXPECT(chg.die_temp==310 && chg.smb_temp==330 && pump_rc==1);
 tick("hot",710,0,710,true,true,7);
 tick("invalid",200,-EIO,710,true,true,7);
 EXPECT(smblib_update_thermal_readings(&chg)==-EIO);
 tick("hold",650,0,650,true,true,7);
 tick("release",600,0,600,false,false,4);
 cp.enabled=false;
 tick("inactive_cp",250,0,250,false,false,7);
 EXPECT(pump_rc==-ENODATA && chg.smb_temp==-ENODATA);
 cp.enabled=true;
 die.adc.status=-EIO;
 tick("die_error_and_hot_connector",710,0,710,true,true,7);
 tick("die_error_and_cool_connector",250,0,250,true,true,7);
 die.adc.status=0;
 pump.adc.status=-EIO;
 tick("active_cp_error",250,0,250,true,true,7);
 pump.adc.status=0;
 tick("recovered",250,0,250,false,false,7);
 tick("boundary",700,0,700,false,false,4);
 tick("over_boundary",701,0,701,true,true,4);
 chg.iio.connector_temp_chan=NULL;
 tick("missing_connector",250,0,701,true,true,4);
 chg.iio.connector_temp_chan=&c;
 tick("restored_connector",250,0,250,false,false,7);
 assert(!smblib_set_sw_thermal_regulation(&chg,false));
 assert(!chg.thermal_regulation_work.work.pending && !awake.set);
 if(errors){printf("ADC_FAIL mismatches=%d\n",errors);return 1;}
 puts("ADC_PASS actual ADC5 processed +1 and CP +1, normal, shutdown, invalid, hysteresis, release, secondary errors and disconnect");
}
"""
with tempfile.TemporaryDirectory() as d:
    if 'struct smb5_thermal_report {' in src:
        code=code.replace('if(errors){', """
 char buf[1024];
 smb5_get_thermal_status(buf,sizeof(buf));
 puts(buf);
 assert(strstr(buf,"active=0 valid=1 die=310 conn=250 pump=330 die_rc=1 conn_rc=1 pump_rc=1"));
 assert(thermal_report.samples==14 && thermal_report.failures==5 && thermal_report.adc_ok==9);
 assert(!smblib_set_sw_thermal_regulation(&chg,true));
 tick("replug_first_error",250,-EIO,250,true,true,0);
 tick("replug_clear",250,0,250,false,false,7);
 assert(!smblib_set_sw_thermal_regulation(&chg,false));
 assert(thermal_report.adc_ok==10 && thermal_report.failures==6);
 assert(!smblib_set_sw_thermal_regulation(&chg,true));
 tick("pump_present_hot",710,0,710,true,true,0);
 chg.cp_psy=NULL;
 tick("selected_pump_missing",250,0,250,true,true,0);
 assert(chg.pump_rc==-ENODEV);
 chg.cp_psy=&cp;
 tick("selected_pump_returned",250,0,250,false,false,7);
 assert(!smblib_set_sw_thermal_regulation(&chg,false));
 if(errors){""")
    p=Path(d)/'adc.c'; p.write_text(code)
    subprocess.run(['cc','-std=gnu11','-Wall','-Werror','-O2',str(p),'-o',d+'/adc'],check=True)
    sys.exit(subprocess.run([d+'/adc']).returncode)
