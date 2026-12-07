"""Check the actual audio watchdog clock after Android suspends all polling."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'host/dsound.c').read_text()
a=s.index('static int64_t mono_us(void) {');b=s.index('\n}',a)+2
src='#include <stdint.h>\n#include <assert.h>\n#include "android_pause.h"\nstatic double now=60;\ndouble host_seconds(void){return now;}\n'+s[a:b]+'''
int main(void) {
 int64_t last=mono_us();now=60.01;android_guest_pause(1);
 now=120;android_guest_pause(0);
 int64_t frames=(mono_us()-last)*44100/1000000;
 assert(frames<442); /* no watchdog polls during the minute-long pause */
 return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
 c=Path(d)/'audio.c';exe=Path(d)/'audio';c.write_text(src)
 subprocess.run(['cc','-DRC_PAUSE_TEST','-pthread','-fsanitize=address,undefined','-I'+str(root/'host'),str(c),str(root/'host/android_pause.c'),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
print('audio watchdog: suspended background interval does not advance cursors')
