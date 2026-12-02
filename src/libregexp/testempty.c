#include "lib9.h"
#include <regexp9.h>

int
main(void)
{
	Resub match[10];
	Reprog *prog;
	char *s;

	prog = regcomplit("");
	if(prog == nil)
		exits("regcomplit failed");
	s = "";
	memset(match, 0, sizeof match);
	if(!regexec(prog, s, match, 10))
		exits("regexec failed");
	if(match[0].s.sp != s || match[0].e.ep != s)
		exits("bad match");
	free(prog);
	exits(nil);
}
