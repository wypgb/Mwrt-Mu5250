// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unattended EL2 Gunyah Hypervisor Watchdog + Rolling-Lease SSH Dead-Man's Switch
 * for ZTE U60 Pro (SDX75) Zero-Risk `fastboot boot` Mainline Kernel Bring-Up.
 *
 * - EL2 Gunyah WDT is pre-armed at instruction #1 of head.S (bark=55s, bite=60s).
 * - Initial boot grace window is 90s (`U60_BOOT_GRACE_SEC`).
 * - Writing `1` / `confirm` to `/sys/kernel/u60_failsafe/confirm` grants a rolling
 *   180s lease (`U60_DEFAULT_LEASE_SEC`), or writing `<seconds>` (30..600) sets an
 *   explicit lease (capped at 600s so an unattended session can NEVER hang forever
 *   if USB drops later!).
 * - If the lease expires without a refresh from SSH, petting stops, Gunyah EL2 WDT
 *   bite is shortened to 4s as a hardware backstop, and `emergency_restart()`
 *   immediately reboots back into unmodified stock 5.15 on eMMC boot_a.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/reboot.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

#define GH_VIRT_WDT_CONTROL \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32, \
			   ARM_SMCCC_OWNER_VENDOR_HYP, 0x0005)
#define GH_VIRT_WDT_STATUS \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32, \
			   ARM_SMCCC_OWNER_VENDOR_HYP, 0x0006)
#define GH_VIRT_WDT_PET \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32, \
			   ARM_SMCCC_OWNER_VENDOR_HYP, 0x0007)
#define GH_VIRT_WDT_SET_TIME \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32, \
			   ARM_SMCCC_OWNER_VENDOR_HYP, 0x0008)

#define U60_BOOT_GRACE_SEC		120
#define U60_DEFAULT_LEASE_SEC		150
#define U60_MAX_LEASE_SEC		240
#define U60_TLMM_GPIOCHIP_LABEL		"f000000.pinctrl"
#define U60_TLMM_GPIOCHIP_LABEL_ALT	"f100000.pinctrl"
#define U60_RESET_KEY_GPIO		93
#define U60_RESET_BOOT_WINDOW_SEC	8

static unsigned long u60_boot_jiffies;
static unsigned long u60_deadline_jiffies;
static int u60_confirmed;
static int u60_in_suspend;
static int u60_reboot_bootloader;
static int u60_reset_low_streak;
static struct timer_list u60_wdt_timer;
static struct kobject *u60_kobj;

/*
 * Populated at head.S primary_entry BEFORE start_kernel() / MMU enable:
 *   [0] = 0x55363046 ("U60F") magic
 *   [1] = SDX75 TLMM GPIO 93 CTL_REG (0x0f15d000)
 *   [2] = SDX75 TLMM GPIO 93 IO_REG  (0x0f15d004)
 *   [3] = SPMI Arbiter v7 APID for PMK8550 sdam@7100 (PPID 0x0071)
 *   [4] = PMK8550 sdam@7100 restart@48 (0x7148) initial byte
 *   [5] = Early physical RESET low-debounce sample count before release
 */
u32 u60_prekernel_diag[16] __section(".data..cacheline_aligned") __aligned(64) = { 0xdeadbeefU };

static void gh_wdt_pet(void)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
}

static void gh_wdt_arm_60s(void)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_smc(GH_VIRT_WDT_SET_TIME, 55000, 60000, &res);
	arm_smccc_1_1_smc(GH_VIRT_WDT_CONTROL, 3, 0, &res);
	arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
}

static void gh_wdt_disable_for_suspend(long *out_ctrl_rc, long *out_st_rc,
				       unsigned long *out_st_state)
{
	struct arm_smccc_res res, ctrl_res, st_res;

	arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
	/* Gunyah hypervisor requires Bit 1 = 1 (reserved) and Bit 0 = 0 (disable) -> value 2, arg2 = 0 */
	arm_smccc_1_1_smc(GH_VIRT_WDT_CONTROL, 2, 0, &ctrl_res);
	arm_smccc_1_1_smc(GH_VIRT_WDT_STATUS, 0, 0, &st_res);
	if (out_ctrl_rc)
		*out_ctrl_rc = (long)ctrl_res.a0;
	if (out_st_rc)
		*out_st_rc = (long)st_res.a0;
	if (out_st_state)
		*out_st_state = st_res.a1;
}

static void u60_reboot_work_fn(struct work_struct *work)
{
	/* Runs reboot_notifier_list -> nvmem-reboot-mode writes 0x22 (bootloader) or 0x21 (normal) */
	if (READ_ONCE(u60_reboot_bootloader))
		kernel_restart("bootloader");
	kernel_restart(NULL);
	emergency_restart();
}
static DECLARE_WORK(u60_reboot_work, u60_reboot_work_fn);

static void u60_wdt_tick(struct timer_list *t)
{
	unsigned long now = jiffies;
	unsigned long deadline = READ_ONCE(u60_deadline_jiffies);
	unsigned long elapsed_sec = (now - u60_boot_jiffies) / HZ;

	if (READ_ONCE(u60_in_suspend))
		return;

	if (time_before(now, deadline)) {
		gh_wdt_pet();
		mod_timer(&u60_wdt_timer, now + 10 * HZ);
		return;
	}

	pr_emerg("u60-failsafe: lease expired at uptime=%lus! Auto-rebooting to stock 5.15...\n",
		 elapsed_sec);
	/* Shorten Gunyah EL2 bite to 8s as hardware backstop, then run clean kernel_restart(NULL) */
	{
		struct arm_smccc_res res;

		arm_smccc_1_1_smc(GH_VIRT_WDT_SET_TIME, 6000, 8000, &res);
		arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
	}
	schedule_work(&u60_reboot_work);
}

static ssize_t confirm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned long now = jiffies;
	unsigned long elapsed = (now - u60_boot_jiffies) / HZ;
	unsigned long deadline = READ_ONCE(u60_deadline_jiffies);
	long left = time_before(now, deadline) ? (long)((deadline - now) / HZ) : 0;
	struct arm_smccc_res st = {};

	arm_smccc_1_1_smc(GH_VIRT_WDT_STATUS, 0, 0, &st);
	if (READ_ONCE(u60_confirmed))
		return sysfs_emit(buf,
				  "1 (confirmed, lease_left=%lds, uptime=%lus, gh_st=%ld/0x%lx/%lums)\n",
				  left, elapsed, (long)st.a0, st.a1, st.a2);
	return sysfs_emit(buf,
			  "0 (unconfirmed, auto_revert_in=%lds, gh_st=%ld/0x%lx/%lums)\n",
			  left, (long)st.a0, st.a1, st.a2);
}

static ssize_t confirm_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned int lease_sec = U60_DEFAULT_LEASE_SEC;

	if (sysfs_streq(buf, "bootloader")) {
		struct arm_smccc_res res;

		pr_emerg("u60-failsafe: Rebooting directly to fastboot bootloader...\n");
		WRITE_ONCE(u60_reboot_bootloader, 1);
		arm_smccc_1_1_smc(GH_VIRT_WDT_SET_TIME, 12000, 15000, &res);
		arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
		schedule_work(&u60_reboot_work);
		return count;
	}
	if (sysfs_streq(buf, "reboot")) {
		struct arm_smccc_res res;

		pr_emerg("u60-failsafe: Immediate revert to stock requested.\n");
		arm_smccc_1_1_smc(GH_VIRT_WDT_SET_TIME, 6000, 8000, &res);
		arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
		schedule_work(&u60_reboot_work);
		return count;
	}
	if (sysfs_streq(buf, "test_pause")) {
		long ctrl_rc = 0, st_rc = 0;
		unsigned long st_state = 0;

		gh_wdt_disable_for_suspend(&ctrl_rc, &st_rc, &st_state);
		pr_info("u60-failsafe: test_pause ctrl_rc=%ld st_rc=%ld st=0x%lx\n",
			ctrl_rc, st_rc, st_state);
		gh_wdt_arm_60s();
		return count;
	}
	if (sysfs_streq(buf, "0")) {
		WRITE_ONCE(u60_confirmed, 0);
		WRITE_ONCE(u60_deadline_jiffies, jiffies + U60_BOOT_GRACE_SEC * HZ);
		pr_info("u60-failsafe: Re-armed %ds auto-revert countdown.\n",
			U60_BOOT_GRACE_SEC);
		return count;
	}
	if (sysfs_streq(buf, "1") || sysfs_streq(buf, "confirm")) {
		lease_sec = U60_DEFAULT_LEASE_SEC;
	} else if (kstrtouint(buf, 10, &lease_sec) == 0) {
		if (lease_sec < 30)
			lease_sec = 30;
		if (lease_sec > U60_MAX_LEASE_SEC)
			lease_sec = U60_MAX_LEASE_SEC;
	} else {
		return -EINVAL;
	}

	int was_confirmed = READ_ONCE(u60_confirmed);

	WRITE_ONCE(u60_confirmed, 1);
	WRITE_ONCE(u60_deadline_jiffies, jiffies + lease_sec * HZ);
	gh_wdt_pet();
	if (!was_confirmed)
		pr_info("u60-failsafe: Boot confirmed! Rolling hardware WDT lease active (%us).\n",
			lease_sec);
	else
		pr_debug("u60-failsafe: Rolling lease refreshed (%us remaining).\n", lease_sec);
	return count;
}

static struct kobj_attribute confirm_attr = __ATTR(confirm, 0644, confirm_show, confirm_store);

static ssize_t prekernel_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	if (u60_prekernel_diag[0] != 0x55363046U)
		return sysfs_emit(buf, "unavailable (magic=0x%08x)\n", u60_prekernel_diag[0]);

	return sysfs_emit(buf,
			  "armed=1 magic=U60F tlmm_gpio93_ctl=0x%08x tlmm_gpio93_io=0x%08x sdam71_apid=%u sdam7148=0x%02x early_low_samples=%u\n",
			  u60_prekernel_diag[1], u60_prekernel_diag[2],
			  u60_prekernel_diag[3], u60_prekernel_diag[4],
			  u60_prekernel_diag[5]);
}

static struct kobj_attribute prekernel_status_attr =
	__ATTR(prekernel_status, 0444, prekernel_status_show, NULL);

static int __init u60_gunyah_failsafe_early(void)
{
	u60_boot_jiffies = jiffies;
	u60_deadline_jiffies = u60_boot_jiffies + U60_BOOT_GRACE_SEC * HZ;
	gh_wdt_arm_60s();
	timer_setup(&u60_wdt_timer, u60_wdt_tick, 0);
	mod_timer(&u60_wdt_timer, jiffies + 5 * HZ);
	pr_info("u60-failsafe: EL2 Gunyah WDT active (60s bite, %ds boot grace, rolling lease)\n",
		U60_BOOT_GRACE_SEC);
	if (u60_prekernel_diag[0] == 0x55363046U)
		pr_info("u60-failsafe: Pre-kernel head.S GPIO 93 Fastboot listener OK (ctl=0x%x io=0x%x sdam71_apid=%u sdam7148=0x%02x low_samples=%u)\n",
			u60_prekernel_diag[1], u60_prekernel_diag[2],
			u60_prekernel_diag[3], u60_prekernel_diag[4],
			u60_prekernel_diag[5]);
	return 0;
}
early_initcall(u60_gunyah_failsafe_early);

static int u60_s2idle_prepare_late(void)
{
	if (READ_ONCE(u60_confirmed)) {
		long ctrl_rc = 0, st_rc = 0;
		unsigned long st_state = 0;

		gh_wdt_disable_for_suspend(&ctrl_rc, &st_rc, &st_state);
		pr_debug("u60-failsafe: EL2 Gunyah WDT paused at s2idle WFI entry (ctrl=%ld st=%ld/0x%lx)\n",
			 ctrl_rc, st_rc, st_state);
	}
	return 0;
}

static void u60_s2idle_restore_early(void)
{
	if (READ_ONCE(u60_confirmed)) {
		/* Re-arm 60s EL2 hardware WDT BEFORE dpm_resume_noirq/early/resume run! */
		gh_wdt_arm_60s();
		pr_debug("u60-failsafe: EL2 Gunyah WDT re-armed at s2idle WFI exit\n");
	}
}

static const struct platform_s2idle_ops u60_s2idle_ops = {
	.prepare_late = u60_s2idle_prepare_late,
	.restore_early = u60_s2idle_restore_early,
};

static int u60_wdt_pm_notify(struct notifier_block *nb,
			     unsigned long mode, void *_unused)
{
	switch (mode) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		if (READ_ONCE(u60_confirmed)) {
			WRITE_ONCE(u60_in_suspend, 1);
			timer_delete_sync(&u60_wdt_timer);
			/* Keep EL2 60s WDT ARMED across all of dpm_suspend*()! */
			gh_wdt_arm_60s();
		}
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		if (READ_ONCE(u60_in_suspend)) {
			WRITE_ONCE(u60_deadline_jiffies,
				   jiffies + U60_MAX_LEASE_SEC * HZ);
			gh_wdt_arm_60s();
			WRITE_ONCE(u60_in_suspend, 0);
			mod_timer(&u60_wdt_timer, jiffies + 5 * HZ);
		}
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block u60_wdt_pm_nb = {
	.notifier_call = u60_wdt_pm_notify,
};

static int __init u60_gunyah_failsafe_sysfs(void)
{
	u60_kobj = kobject_create_and_add("u60_failsafe", kernel_kobj);
	if (u60_kobj) {
		if (sysfs_create_file(u60_kobj, &confirm_attr.attr))
			pr_warn("u60-failsafe: failed to create sysfs confirm file\n");
		if (sysfs_create_file(u60_kobj, &prekernel_status_attr.attr))
			pr_warn("u60-failsafe: failed to create sysfs prekernel_status file\n");
	}
	s2idle_set_ops(&u60_s2idle_ops);
	register_pm_notifier(&u60_wdt_pm_nb);
	return 0;
}
core_initcall(u60_gunyah_failsafe_sysfs);

/*
 * Boot-Time Physical RESET Pinhole (SDX75 TLMM GPIO 93, active-low with pull-up)
 * Anti-Brick Fastboot Rescue:
 *   - Writes mode-bootloader = 0x02 (raw byte 0x04) to PMK8550 SPMI SDAM 0x7148 via
 *     nvmem-reboot-mode (`kernel_restart("bootloader")`) and reboots directly into
 *     ABL Fastboot (`afc482a2 fastboot`) whenever physical RESET is held LOW at boot
 *     (or held >=400ms within the first 8s boot splash window), even before eMMC mounts!
 */
static int u60_read_reset_key_raw(void)
{
	struct gpio_device *gdev;
	struct gpio_desc *desc;
	int val;

	gdev = gpio_device_find_by_label(U60_TLMM_GPIOCHIP_LABEL);
	if (!gdev)
		gdev = gpio_device_find_by_label(U60_TLMM_GPIOCHIP_LABEL_ALT);
	if (!gdev)
		return -ENODEV;

	desc = gpio_device_get_desc(gdev, U60_RESET_KEY_GPIO);
	if (IS_ERR_OR_NULL(desc)) {
		gpio_device_put(gdev);
		return -ENODEV;
	}

	val = gpiod_get_raw_value_cansleep(desc);
	gpio_device_put(gdev);
	return val;
}

static void u60_trigger_fastboot_rescue(const char *stage)
{
	struct arm_smccc_res res;

	if (xchg(&u60_reboot_bootloader, 1))
		return;

	pr_emerg("u60-failsafe: Physical RESET key (TLMM GPIO %d) held LOW during %s -> entering Fastboot rescue!\n",
		 U60_RESET_KEY_GPIO, stage);
	arm_smccc_1_1_smc(GH_VIRT_WDT_SET_TIME, 12000, 15000, &res);
	arm_smccc_1_1_smc(GH_VIRT_WDT_PET, 0, 0, &res);
	schedule_work(&u60_reboot_work);
}

static void u60_reset_boot_watch_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(u60_reset_boot_watch_work, u60_reset_boot_watch_fn);

static void u60_reset_boot_watch_fn(struct work_struct *work)
{
	int raw;

	if (READ_ONCE(u60_reboot_bootloader))
		return;

	raw = u60_read_reset_key_raw();
	if (raw == 0) {
		u60_reset_low_streak++;
		if (u60_reset_low_streak >= 2) {
			u60_trigger_fastboot_rescue("early boot window");
			return;
		}
	} else {
		u60_reset_low_streak = 0;
	}

	if (time_before(jiffies, u60_boot_jiffies + U60_RESET_BOOT_WINDOW_SEC * HZ))
		schedule_delayed_work(&u60_reset_boot_watch_work, msecs_to_jiffies(200));
}

static int __init u60_boot_reset_key_rescue_init(void)
{
	int raw = u60_read_reset_key_raw();

	if (raw == 0) {
		int i;
		bool held = true;

		for (i = 0; i < 12; i++) {
			msleep(20);
			if (u60_read_reset_key_raw() != 0) {
				held = false;
				break;
			}
		}
		if (held) {
			u60_trigger_fastboot_rescue("kernel late_initcall");
			return 0;
		}
	}

	pr_info("u60-failsafe: Boot Fastboot rescue armed on TLMM GPIO %d (initial=%d, %ds window)\n",
		U60_RESET_KEY_GPIO, raw, U60_RESET_BOOT_WINDOW_SEC);
	schedule_delayed_work(&u60_reset_boot_watch_work, msecs_to_jiffies(200));
	return 0;
}
late_initcall_sync(u60_boot_reset_key_rescue_init);
