#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../modemd.h"

int modemd_at_cmd(struct modemd_at *a, const char *c, char *r, size_t l, int t)
{ (void)a; (void)c; if (r && l) r[0] = 0; (void)t; return -1; }
int modemd_at_open(const char *d, int b) { (void)d; (void)b; return -1; }
void modemd_at_close(struct modemd_at *a) { (void)a; }
int modemd_at_cmd_prompt(struct modemd_at *a, const char *c, const char *p, size_t pl, char e, char *r, size_t l, int t)
{ (void)a; (void)c; (void)p; (void)pl; (void)e; (void)r; (void)l; (void)t; return -1; }
int modemd_at_expect(struct modemd_at *a, const char *p, char *o, size_t l)
{ (void)a; (void)p; (void)o; (void)l; return -1; }
int modemd_parse_reg(const char *r, char *st, size_t l)
{ (void)r; if (st && l) st[0] = 0; return -1; }

int main(void)
{
	struct modemd m;
	char plan[512], body[256];
	memset(&m, 0, sizeof(m));
	assert(modemd_data_plan("internet", plan, sizeof(plan)) == 0);
	assert(strstr(plan, "ccmni0") != NULL);
	assert(strstr(plan, "apn=internet") != NULL);
	assert(strstr(plan, "route=") != NULL);
	m.at_ok = 1;
	m.at.fd = -1;
	assert(modemd_data_up(&m, "internet", NULL, NULL) != 0);
	assert(!strcmp(m.data_state, "down"));
	assert(modemd_data_status(&m, body, sizeof(body)) == 0);
	assert(strstr(body, "status=down") != NULL);
	puts("test_data_plan: OK");
	return 0;
}
