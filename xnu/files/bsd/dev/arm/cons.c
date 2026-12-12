/*
 * Copyright (c) 2000-2007 Apple Inc. All rights reserved.
 */
/*
 * Copyright (c) 1987, 1988 NeXT, Inc.
 *
 * HISTORY 7-Jan-93  Mac Gillon (mgillon) at NeXT Integrated POSIX support
 *
 * 12-Aug-87  John Seamons (jks) at NeXT Ported to NeXT.
 */

/*
 * Indirect driver for console.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/ioctl.h>
#include <sys/tty.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>
#include <string.h>

struct tty      *constty;               /* current console device */

/*
 * The km driver supplied the default console device for the systems
 * (usually a raw frame buffer driver, but potentially a serial driver).
 */
extern struct tty *km_tty[1];

/*
 * cdevsw[] entries for the console device driver
 */
int cnopen(__unused dev_t dev, int flag, int devtype, proc_t pp);
int cnclose(__unused dev_t dev, int flag, int mode, proc_t pp);
int cnread(__unused dev_t dev, struct uio *uio, int ioflag);
int cnwrite(__unused dev_t dev, struct uio *uio, int ioflag);
int cnioctl(__unused dev_t dev, u_long cmd, caddr_t addr, int flg, proc_t p);
int cnselect(__unused dev_t dev, int flag, void * wql, proc_t p);

static dev_t
cndev(void)
{
	if (constty) {
		return constty->t_dev;
	} else {
		return km_tty[0]->t_dev;
	}
}

int
cnopen(__unused dev_t dev, int flag, int devtype, struct proc *pp)
{
	dev = cndev();
	return (*cdevsw[major(dev)].d_open)(dev, flag, devtype, pp);
}


int
cnclose(__unused dev_t dev, int flag, int mode, struct proc *pp)
{
	dev = cndev();
	return (*cdevsw[major(dev)].d_close)(dev, flag, mode, pp);
}


int
cnread(__unused dev_t dev, struct uio *uio, int ioflag)
{
	dev = cndev();
	return (*cdevsw[major(dev)].d_read)(dev, uio, ioflag);
}


static int
cn_launchd_quiet(void)
{
	static int cached = -1;
	if (cached < 0) {
		uint32_t v = 0;
		cached = (PE_parse_boot_argn("launchd_quiet", &v, sizeof(v)) && v != 0) ? 1 : 0;
	}
	return cached;
}

int
cnwrite(__unused dev_t dev, struct uio *uio, int ioflag)
{
	if (cn_launchd_quiet() && uio != NULL && uio_resid(uio) >= 22) {
		user_size_t first_len = uio_curriovlen(uio);
		if (first_len >= 22) {
			char head[22];
			user_addr_t base = uio_curriovbase(uio);
			bool got = false;
			if (uio_isuserspace(uio)) {
				got = (copyin(base, head, sizeof(head)) == 0);
			} else if (base != 0) {
				memcpy(head, (const void *)(uintptr_t)base, sizeof(head));
				got = true;
			}
			if (got && memcmp(head, "com.apple.xpc.launchd|", 22) == 0) {
				while (uio_resid(uio) > 0) {
					user_size_t len = uio_curriovlen(uio);
					if (len == 0) {
						uio_setresid(uio, 0);
						break;
					}
					uio_update(uio, len);
				}
				return 0;
			}
		}
	}
	dev = cndev();
	return (*cdevsw[major(dev)].d_write)(dev, uio, ioflag);
}


int
cnioctl(__unused dev_t dev, u_long cmd, caddr_t addr, int flag, struct proc *p)
{
	dev = cndev();

	/*
	 * XXX This check prevents the cons.c code from being shared between
	 * XXX all architectures; it is probably not needed on ARM, either,
	 * XXX but I have no test platforms or ability to run a kernel.
	 *
	 * Superuser can always use this to wrest control of console
	 * output from the "virtual" console.
	 */
	if ((unsigned) cmd == TIOCCONS && constty) {
		int             error = proc_suser(p);
		if (error) {
			return error;
		}
		constty = NULL;
		return 0;
	}
	return (*cdevsw[major(dev)].d_ioctl)(dev, cmd, addr, flag, p);
}


int
cnselect(__unused dev_t dev, int flag, void *wql, struct proc *p)
{
	dev = cndev();
	return (*cdevsw[major(dev)].d_select)(dev, flag, wql, p);
}
