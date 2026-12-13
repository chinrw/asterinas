# SPDX-License-Identifier: MPL-2.0
"""Build a matched series from the two source trees. Only used on the fork diagnostic ref."""
import re
import subprocess
import sys
from pathlib import Path

src = Path("test/initramfs/src/regression")
dest = Path(sys.argv[1]) if len(sys.argv) > 1 else src
base = "b995536e38d08dd850ff82ef6146aa8e63cbba47"
head = "6735a1ec680b9b4c4393937a31b7f2f97c008425"

def read(ref, name):
    return subprocess.check_output(["git", "show", f"{ref}:{src}/{name}"], text=True)

def save(name, data):
    p = dest / name
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(data)

def replace(s, old, new):
    assert s.count(old) == 1, old
    return s.replace(old, new)

legacy = read(base, "common/test.h")
i = legacy.index('fprintf(stderr, "%s: `%s` passed')
j = legacy.index('\n\t}', i)
save("common/legacy.h", legacy)
save("common/quiet.h", legacy[:i] + legacy[j+2:])
for name in ["test.h", "assertions.h"]:
    save("common/" + name, read(head, "common/" + name))

# Isolate the VT query and its ordinary setup. Do not open the other terminals.
vt = read(base, "device/vt/vt_ioctl.c")
vt = vt[:vt.index('static const struct vt_mode')] + vt[vt.index("static volatile int sigusr1_received"):vt.index('static int get_active_vt')]
v = read(base, "device/vt/vt_ioctl.c")
vt += v[v.index("FN_SETUP(setup_signals_and_vt)"):v.index("FN_TEST(vt_index_validation)")]
vt += v[v.index("FN_TEST(vt_openqry_reflects_opened_vt)"):v.index('FN_TEST(vt_reldisp_without_pending_switch)')]
vt += v[v.index("FN_SETUP(cleanup)"):]
vt = replace(vt, 'FN_TEST(vt_openqry_reflects_opened_vt)\n{', 'FN_TEST(vt_openqry_reflects_opened_vt)\n{\n\talarm(12);')
converted_vt = vt.replace('FN_SETUP(setup_signals_and_vt)', 'FN_BEFORE_ALL(setup_signals_and_vt)').replace('FN_SETUP(cleanup)', 'FN_AFTER_ALL(cleanup)').replace('END_SETUP()', '').replace('END_TEST()', '')
converted_vt = converted_vt.replace('CHECK(', 'ASSERT_SUCC(').replace('TEST_SUCC(', 'ASSERT_SUCC(')
converted_vt = re.sub(r'TEST_RES\((\w+), (.+)\);',lambda m: 'ASSERT('+m[2].replace('_ret',m[1])+');',converted_vt)
assert 'TEST_RES' not in converted_vt
at = 'ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));'
fixed_vt = replace(converted_vt,at,at+'''
#ifndef __asterinas__
    for (int i=0; i<100 && next_vt_after_close != next_vt; ++i) {
        usleep(10000);
        ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));
    }
#endif''')

# Change only the drain protocol between the two new-framework variants.
old_pty = read(base, "device/pty/pty_blocking.c")
fixed_pty = read(head, "device/pty/pty_blocking.c")
converted_pty = fixed_pty.replace('#include <pty.h>', '#include <pty.h>\n#include <sys/ioctl.h>')
converted_pty = (converted_pty[:converted_pty.index('// An empty FIONREAD')] +
                 old_pty[old_pty.index('static int read_all('):old_pty.index('#define PTR_VOID_FALSE')] +
                 converted_pty[converted_pty.index('#define PTR_VOID_FALSE'):])
converted_pty = replace(converted_pty,"write_repeat(slave, 'b', 1)", "write_repeat(slave, 'a', 1)")
converted_pty = replace(converted_pty, 'drain_echoes(master)', "read_all(master, 'a')")
converted_pty = replace(converted_pty, 'RUN_BLOCKING_TEST(write_slave);', "RUN_BLOCKING_TEST(write_slave);\n\tASSERT_SUCC(read_all(master, 'a'));")

for name, original, migrated, fixed in [('vt',vt,converted_vt,fixed_vt), ('pty',old_pty,converted_pty,fixed_pty)]:
    for key,code in [('old',original.replace('common/test.h','common/legacy.h')),
                     ('quiet',original.replace('common/test.h','common/quiet.h')),
                     ('new',migrated),('fixed',fixed)]:
        if name=='pty':
            # Observe the verdict only after it was made, preserving errno for the old macro.
            code,n = re.subn(r'if \(ended != 1\)\s*\\\n\s*return PTR_VOID_FALSE;',lambda m:
                'if (ended != 1) { int e=errno; fprintf(stderr,"TTY_EARLY %s errno=%d\\n",#name,e); errno=e; return PTR_VOID_FALSE; }',code)
            assert n==1
            code=replace(code,'FN_TEST(pty_blocking)\n{','FN_TEST(pty_blocking)\n{\n\talarm(12);')
        save(f"device/{name}/sample_{key}.c",code)
save("device/run_test.sh", Path("tools/tty-sample/run.sh").read_text())
