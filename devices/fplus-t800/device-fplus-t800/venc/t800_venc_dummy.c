/* Link-time stub so the helper executable gets DT_NEEDED libc.so/libdl.so
 * even when built without the vendor bionic libraries. */
int t800_venc_dummy_symbol(void)
{
	return 0;
}
