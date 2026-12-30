#ifndef PSP2_COMPAT_H
#define PSP2_COMPAT_H

#ifdef PSP2

#define DIGITALRATE 48000

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#ifndef NAME_MAX
#define NAME_MAX 260
#endif

#endif /* PSP2 */

#endif /* PSP2_COMPAT_H */
