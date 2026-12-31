/* 
   Netdrive Samba client plugin
   samba library wrappers
   Copyright (C) netlabs.org 2003-2019

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.
   
   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.
   
   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.  
*/

#include "includes.h"
#include "rpc_client/cli_pipe.h"
#include "librpc/gen_ndr/ndr_srvsvc_c.h"
#include "libsmb/libsmb.h"
#include "libsmb/clirap.h"
#include "lib/util/tevent_ntstatus.h"
#include "param.h"
#include "smb/smbXcli_base.h"
#include "libcli/smb/smb2_negotiate_context.h"
#include "trans2.h"
#include "smbwrp.h"
#include "util.h"

#ifndef ERROR_BUFFER_OVERFLOW
#define ERROR_BUFFER_OVERFLOW 111 /* OS/2 base error code */
#endif
bool writeLog(); //defined in debug.c
int getfindinfoL(Connection * pConn, void * plist, smbwrp_fileinfo * finfo, u_long ulAttribute, char * mask); // defined in ndpsmb.c
struct smb2_hnd {
	uint64_t fid_persistent;
	uint64_t fid_volatile;
};

bool windows_parent_dirname(TALLOC_CTX *mem_ctx,
				const char *dir,
				char **parent,
				const char **name);
NTSTATUS map_fnum_to_smb2_handle(struct cli_state *cli,
				uint16_t fnum,		/* In */
				struct smb2_hnd **pph);	/* Out */

NTSTATUS parse_finfo_id_both_directory_info(uint8_t *dir_data,
				uint32_t dir_data_length,
				struct file_info *finfo,
				uint32_t *next_offset);
NTSTATUS net_share_enum_rpc(struct cli_state *cli,
                   void (*fn)(const char *name,
                              uint32_t type,
                              const char *comment,
                              void *state),
                   void *state);

void cli_list_sync_cb(struct tevent_req *subreq);

NTSTATUS cli_cm_force_encryption_creds(struct cli_state *c,
					      struct cli_credentials *creds,
					      const char *sharename);

struct loadparm_context *samba_cmdline_get_lp_ctx(void);

/*
 * Wrapper for cli_errno to return not connected error on negative fd
 * Now returns an OS/2 return code instead of lerrno.
 */
int os2cli_errno(cli_state * cli)
{
	return maperror(cli_errno(cli));
}

void smbwrp_Logging()
{
	char slogfile[_MAX_PATH +1] = {0};
	char slogfilename[] = "log.smbc";
	char *env = getenv("LOGFILES");
	if (env != NULL)
	{
		strncpy(slogfile, env, sizeof(slogfile) -1);
		strncat(slogfile, "\\", sizeof(slogfile) - strlen(slogfile) -1);
		strncat(slogfile, slogfilename, sizeof(slogfile) - strlen(slogfile) -1);
	}
	else
	{
		strncpy(slogfile, slogfilename, sizeof(slogfile) -1);
	}

	// init samba for debug messages
	setup_logging(slogfile, DEBUG_FILE);
	lp_set_logfile(slogfile);
	reopen_logs();
}

const char * smbwrp_getVersion()
{
	return samba_version_string();
}

int _System smbwrp_getclisize(void)
{
	return sizeof(struct cli_state);
}

/***************************************************** 
initialise structures
*******************************************************/
int _System smbwrp_init(void)
{
	static int initialised = 0;

	/* Intentionally never freed: provides a long-lived talloc_tos() context. */
	TALLOC_CTX *frame = talloc_stackframe();

	if (initialised) 
	{
		return 0;
	}
	initialised = 1;

	smb_init_locale();

	if (!lp_load_client(get_dyn_CONFIGFILE())) {
		debuglocal(0,"Can't load %s, defaults are used!\n",get_dyn_CONFIGFILE());
	}
	load_interfaces();

	if (writeLog())
	{
		smbwrp_Logging();
	}

	return 0;

}

void smbwrp_initthread(void)
{
	/*
	Block SIGPIPE (from lib/util_sock.c: write())
	It is not needed and should not stop execution
	*/
	BlockSignals(True, SIGPIPE);
}


/***************************************************** 
return a connection to a server
loosely based on do_connect() from libsmb/clidfs.c
*******************************************************/
int _System smbwrp_connect( Resource* pRes, cli_state ** cli)
{
    	smbwrp_server * srv = &pRes->srv;
	char * server = srv->server_name;
	char * share = *(srv->share_name) ? srv->share_name : "IPC$";
	char * workgroup = NULL;
	struct nmb_name called, calling;
	char *p, *server_n = server;
	struct cli_state * c = NULL;
	int loginerror = 0;
	NTSTATUS status;
	int port = 0; //NBT_SMB_PORT;
	int name_type= 0x20;
	int flags = 0;
	struct cli_credentials *creds = NULL;
	TALLOC_CTX *ctx = talloc_tos();
	struct smb2_negotiate_contexts *in_contexts = NULL;
	struct smb2_negotiate_contexts *out_contexts = NULL;

	const char *name = NULL;


	if (strlen(srv->workgroup)>0) {
		workgroup = srv->workgroup;
	}

	creds = cli_session_creds_init(ctx,
				       srv->username,
				       workgroup,
				       NULL, /* realm */
				       srv->password,
				       pRes->krb5support, /* use_kerberos */
				       pRes->krb5support, /* fallback_after_kerberos */
				       false, /* use_ccache */
				       false); /* password_is_nt_hash */
	if (creds == NULL) {
		debuglocal(1,"cli_session_creds_init failed\n");
		return 2;
	}
	enum protocol_types protocol = PROTOCOL_NONE;
	enum smb_signing_setting signing_state =
		cli_credentials_get_smb_signing(creds);
	enum smb_encryption_setting encryption_state =
		cli_credentials_get_smb_encryption(creds);

	if (encryption_state >= SMB_ENCRYPTION_DESIRED) {
		signing_state = SMB_SIGNING_REQUIRED;
	}

	debuglocal(1,"Connecting to \\\\%s:*********@%s:%s\\%s. Master %s:%d\n", srv->username, workgroup ? workgroup : "", server, share, srv->master, srv->ifmastergroup);

	if (pRes->ntlmv1support) {
		struct loadparm_context *lp_ctx;
		lp_ctx = samba_cmdline_get_lp_ctx();
		lpcfg_set_cmdline(lp_ctx, "client ntlmv2 auth","no");
	}

	if (pRes->encryptionsupport) {
		signing_state = SMB_SIGNING_REQUIRED;
	}

	status = cli_connect_nb(
		NULL, server, NULL, port, name_type, 
		NULL,
		signing_state,
		flags,
		&c);

	if (!NT_STATUS_IS_OK(status)) {
		debuglocal(4,"Connection to %s failed (Error %s)\n",
				server,
				nt_errstr(status));
		TALLOC_FREE(creds);
		return 3;
	}

	/* Tie the credentials lifetime to the connection, cli_shutdown() frees them. */
	talloc_steal(c, creds);

	DEBUG(4,(" session request ok, c->timeout = %d\n",c->timeout));

	in_contexts = talloc_zero(ctx, struct smb2_negotiate_contexts);
	if (in_contexts == NULL) {
		cli_shutdown(c);
		return 2;
	}

	status = smb2_negotiate_context_add(
		in_contexts,
		in_contexts,
		SMB2_POSIX_EXTENSIONS_AVAILABLE,
		(const uint8_t *)SMB2_CREATE_TAG_POSIX,
		strlen(SMB2_CREATE_TAG_POSIX));
	if (!NT_STATUS_IS_OK(status)) {
		TALLOC_FREE(in_contexts);
		cli_shutdown(c);
		return 2;
	}

	status = smbXcli_negprot(c->conn,
				 c->timeout,
				 lp_client_min_protocol(),
				 lp_client_max_protocol(),
				 in_contexts,
				 ctx,
				 &out_contexts);
	TALLOC_FREE(in_contexts);

	if (!NT_STATUS_IS_OK(status)) {
		debuglocal(4,"protocol negotiation failed: %s\n",
			 nt_errstr(status));
		cli_shutdown(c);
		return 3;
	}

	protocol = smbXcli_conn_protocol(c->conn);
	debuglocal(4," negotiated dialect[%s] against server[%s]\n",
		 smb_protocol_types_string(protocol),
		 smbXcli_conn_remote_name(c->conn));

	if (protocol >= PROTOCOL_SMB2_02) {
		/* Ensure we ask for some initial credits. */
		smb2cli_conn_set_max_credits(c->conn, DEFAULT_SMB2_MAX_CREDITS);
	}

	status = cli_session_setup_creds(c, creds);
	if (!NT_STATUS_IS_OK(status)) {
		loginerror = 1; // save the login error

		/* If a password was not supplied then
		 * try again with a null username. */
		if (srv->password[0] || !srv->username[0] ||
			encryption_state == SMB_ENCRYPTION_REQUIRED ||
			smbXcli_conn_signing_mandatory(c->conn) ||
			cli_credentials_authentication_requested(creds) ||
			cli_credentials_is_anonymous(creds) ||
		!NT_STATUS_IS_OK(status = cli_session_setup_anon(c))) {
			debuglocal(1,"session setup failed: %s\n",
				 nt_errstr(status));
			if (NT_STATUS_EQUAL(status,
					    NT_STATUS_MORE_PROCESSING_REQUIRED))
				debuglocal(4,"did you forget to run kinit?\n");
			cli_shutdown(c);
			return 6;
		}
		debuglocal(4,"Anonymous login successful\n");
	}

	if (!NT_STATUS_IS_OK(status)) {
		debuglocal(4,"cli_init_creds() failed\n");
		cli_shutdown(c);
		// if loginerror is != 0 means normal login failed, but anonymous login worked
		if (loginerror !=0)
			return 6;
		else
			return 7;
	}

	debuglocal(4," session setup ok.\n");

	if (encryption_state >= SMB_ENCRYPTION_DESIRED) {
		status = cli_cm_force_encryption_creds(c,
						       creds,
						       share);
		if (!NT_STATUS_IS_OK(status)) {
			switch (encryption_state) {
			case SMB_ENCRYPTION_DESIRED:
				break;
			case SMB_ENCRYPTION_REQUIRED:
			default:
				cli_shutdown(c);
				return 6;
			}
		}
	}

	/* must be a normal share */
 
	status = cli_tree_connect_creds(c, share, "?????", creds);

	if (!NT_STATUS_IS_OK(status)) {
		debuglocal(4,"tree connect failed: %s\n", nt_errstr(status));
		cli_shutdown(c);
		return 10;
	}

	TALLOC_FREE(creds);

	debuglocal(4," tconx ok.\n");

	cli_set_timeout(c, 60*1000);
	
	// save cli_state pointer
	*cli = c;

	return 0;
}

/***************************************************** 
close a connection to a server
*******************************************************/
void _System smbwrp_disconnect( Resource* pRes, cli_state * cli)
{
	if (pRes && cli)
	{
		// this call will free all buffers, close handles and free cli mem
		cli_shutdown( cli);
	}
}



/***************************************************** 
a wrapper for open()
*******************************************************/
int _System smbwrp_open(cli_state * cli, smbwrp_file * file)
{
	uint16_t fd = 0;

	if (!cli || !file || !*file->fname) 
	{
		return maperror(EINVAL);
	}
	if (file->denymode < DENY_ALL || file->denymode > DENY_NONE) 
	{
		file->denymode = DENY_NONE;
	}

	debuglocal(4,"cli_open(%s) attr %08x mode %02x denymode %02x\n", file->fname, file->openattr, file->openmode, file->denymode);

	if (!NT_STATUS_IS_OK(cli_open(cli, file->fname, file->openmode, file->denymode, &fd)))
	{	
		return os2cli_errno(cli);
	}
	file->fd = fd;
	file->updatetime = 0;
	file->offset = 0;
	return 0;
}

/***************************************************** 
a wrapper for read()
*******************************************************/
int _System smbwrp_read(cli_state * cli, smbwrp_file * file, void *buf, unsigned long count, unsigned long * result)
{
	NTSTATUS status;
	size_t nread = 0;

	if (!cli || !file || !buf || !result) 
	{
		return maperror(EINVAL);
	}
	*result = 0;
	status = cli_read(cli, file->fd, buf, file->offset, count, &nread);
	if (!NT_STATUS_IS_OK(status)) 
	{
		debuglocal(4," smbwrp_read failed: %s\n", nt_errstr(status));
		return os2cli_errno(cli);
	}

	file->offset += nread;
	*result = nread;
	debuglocal(4," smbwrp_read successful, nread = %d\n",nread);
	return 0;	
}

	

/***************************************************** 
a wrapper for write()
*******************************************************/
int _System smbwrp_write(cli_state * cli, smbwrp_file * file, void *buf, unsigned long count, unsigned long * result)
{
	NTSTATUS status;
	size_t ret;

	if (!cli || !file || !buf || !result) 
	{
		return maperror(EINVAL);
	}
	
	*result = 0;
//debuglocal(1,("Write %x %d %lld %d", cli, file->fd, file->offset, count));
	status = cli_writeall(cli, file->fd, 0, buf, file->offset, count, &ret);
	if (!NT_STATUS_IS_OK(status)) {
		return os2cli_errno(cli);
	}

	file->updatetime = 1;
	file->offset += ret;
	*result = ret;
	return 0;	
}

/***************************************************** 
a wrapper for close()
*******************************************************/
int _System smbwrp_close(cli_state * cli, smbwrp_file * file)
{
	int rc = 0;
	if (!cli || !file) 
	{
		return maperror(EINVAL);
	}

	debuglocal(4,"smpwrp_close updatetime: %d\n", file->updatetime);

	if (file->updatetime == 1)
	{
		file->btime = 0; //no change
		file->mtime = time(NULL);
		file->atime = 0; //no change
		file->ctime = 0; //no change
		debuglocal(4,"cli_close new mtime %lu\n", file->mtime);
	}
	
	if (!NT_STATUS_IS_OK(cli_close(cli, file->fd)))
	{
		rc = os2cli_errno(cli);
	}

	if (!rc && (file->openattr || file->mtime || file->ctime))
	{
		debuglocal(4,"Set pathinfo on close %s %08x b%d a%d m%d c%d\n", file->fname, file->openattr, file->btime, file->atime, file->mtime, file->ctime);

		if (!NT_STATUS_IS_OK(cli_setpathinfo_ext(cli, file->fname, convert_time_t_to_timespec(file->btime), convert_time_t_to_timespec(file->atime), convert_time_t_to_timespec(file->mtime), convert_time_t_to_timespec(file->ctime), file->openattr))) 
		{
		debuglocal(4,"cli_setpathinfo_ext in smbwrp_close failed - %d\n", os2cli_errno(cli));
				//rc = os2cli_errno(cli);
		}
	}

	file->openattr = 0;
	file->btime = 0;
	file->atime = 0;
	file->mtime = 0;
	file->ctime = 0;
	file->updatetime = 0;
	file->fd = -1;
	file->offset = 0;
	*file->fname = 0;
	return rc;
}

int _System smbwrp_setfilesize(cli_state * cli, smbwrp_file * file, long long newsize)
{
	if (!cli || !file) 
	{
		return maperror(EINVAL);
	}

	debuglocal(4,"smbwrp_setnewfilesize(%s) %lld\n", file->fname, newsize);
	if (!NT_STATUS_IS_OK(cli_ftruncate(cli, file->fd, newsize)))
	{
		debuglocal(4,"smbwrp_setnewfilesize - cli_ftruncate errno = %d\n",cli_errno(cli));
		return os2cli_errno(cli);
	}
	return 0;
}

/***************************************************** 
a wrapper for rename()
*******************************************************/
int _System smbwrp_rename(cli_state * cli, char *oldname, char *newname)
{
	if (!cli || !oldname || !newname) 
	{
		return maperror(EINVAL);
	}

	debuglocal(1,"Rename <%s> -> <%s>\n", oldname, newname);
	if (!NT_STATUS_IS_OK(cli_rename(cli, oldname, newname, false)))
	{
		return os2cli_errno(cli);
	}
	return 0;
}


/***************************************************** 
a wrapper for chmod()
*******************************************************/
int _System smbwrp_setattr(cli_state * cli, smbwrp_fileinfo *finfo)
{
	if (!cli || !finfo || !*finfo->fname) 
	{
		return maperror(EINVAL);
	}

debuglocal(4,"Setting on <%s> attr %04x, time %lu (timezone /%lu\n", finfo->fname, finfo->attr, finfo->mtime, finfo->mtime + get_time_zone(finfo->mtime));
	// we already have gmt time, so no need to add timezone
	// if (!cli_setatr(cli, finfo->fname, finfo->attr, finfo->mtime + (finfo->mtime == 0 ? 0 : get_time_zone(finfo->mtime)))
	if (!NT_STATUS_IS_OK(cli_setatr(cli, finfo->fname, finfo->attr, finfo->mtime))
		&& !NT_STATUS_IS_OK(cli_setatr(cli, finfo->fname, finfo->attr, 0)))
	{
		return os2cli_errno(cli);
	}	
	return 0;
}

/***************************************************** 
a wrapper for unlink()
*******************************************************/
int _System smbwrp_unlink(cli_state * cli, const char *fname)
{
	if (!cli || !fname) 
	{
		return maperror(EINVAL);
	}
	if (!NT_STATUS_IS_OK(cli_unlink(cli, fname, aSYSTEM | aHIDDEN))) 
	{
		return os2cli_errno(cli);
	}
	return 0;
}

/***************************************************** 
a wrapper for lseek()
*******************************************************/
int _System smbwrp_lseek(cli_state * cli, smbwrp_file * file, int whence, long long offset)
{
	off_t size;
	NTSTATUS status;

	if (!cli || !file) 
	{
		return maperror(EINVAL);
	}

	debuglocal(4,"lseek %d %lld %lld\n", whence, offset, file->offset);

	switch (whence) {
	case SEEK_SET:
		if (offset < 0)
		{
			return maperror(EINVAL);
		}
		file->offset = offset;
		break;
	case SEEK_CUR:
		if (offset < 0 && (unsigned long long)(-offset) > file->offset)
		{
			return maperror(EINVAL);
		}
		file->offset += offset;
		break;
	case SEEK_END:
		if (offset > 0)
		{
			return maperror(EINVAL);
		}
		if (!NT_STATUS_IS_OK(cli_qfileinfo_basic(cli, file->fd, 
				   NULL, &size, NULL, NULL, NULL, 
				   NULL, NULL)) /*&&
		    !NT_STATUS_IS_OK(smbcli_getattrE(cli, file->fd, 
				  NULL, &size, NULL, NULL, NULL))*/)
		{
			/*  There is a behavioral change in SMB2 compared to SMB1 
			    When SMB2 opens a file in write only mode SMB2 GetInfo
			    requests fail with NT_STATUS_ACCESS_DENIED
			    It would be better to check the cli_qfileinfo_basic
			    return for NT_STATUS_ACCESS_DENIED and only then map
			    the return code to 0.  Otherwise we are likely to
			    have hard to find errors in the future.
			*/

			if ((file->openmode & O_ACCMODE) != O_WRONLY)
				return os2cli_errno(cli);
			else {
				return 0;
			}
		}
		if (size + offset < 0)
		{
			return maperror(EINVAL);
		}
		file->offset = size + offset;
		break;
	default: return maperror(EINVAL);
	}

	return 0;
}

/***************************************************** 
try to do a QPATHINFO and if that fails then do a getatr
this is needed because win95 sometimes refuses the qpathinfo
loosely based on SMBC_getatr() from source3/libsmb/libsmb_file.c
*******************************************************/
int _System smbwrp_getattr(smbwrp_server *srv, cli_state * cli, smbwrp_fileinfo *finfo)
{
	SMB_INO_T ino = 0;
	struct timespec btime;
	struct timespec atime;
	struct timespec mtime;
	struct timespec ctime;
	mode_t mode = S_IFREG;

	if (!cli || !finfo || !*finfo->fname) 
	{
		return maperror(EINVAL);
	}
	debuglocal(4,"getattr %d %d <%s>\n", smb1cli_conn_capabilities(cli->conn) & CAP_NOPATHINFO2, smb1cli_conn_capabilities(cli->conn) & CAP_NT_SMBS, finfo->fname);

	if (NT_STATUS_IS_OK(cli_qpathinfo2(cli, finfo->fname, &btime, &atime, &mtime, &ctime,
			   (off_t *)&finfo->size, (uint32_t*) &finfo->attr, &ino, &mode)))
	{
		finfo->attr &= 0x7F;
		finfo->btime = convert_timespec_to_time_t(btime);
		finfo->atime = convert_timespec_to_time_t(atime);
		finfo->mtime = convert_timespec_to_time_t(mtime);
		finfo->ctime = convert_timespec_to_time_t(ctime);
		return 0;
	}

	debuglocal(4, "smbwrp_getattr, calling cli_qpathinfo3\n");
	if (NT_STATUS_IS_OK(cli_qpathinfo3(cli, finfo->fname, &btime, &atime, &mtime, &ctime,
			   (off_t *)&finfo->size, (uint32_t*) &finfo->attr, &ino)))
	{
		finfo->attr &= 0x7F;
		finfo->btime = convert_timespec_to_time_t(btime);
		finfo->atime = convert_timespec_to_time_t(atime);
		finfo->mtime = convert_timespec_to_time_t(mtime);
		finfo->ctime = convert_timespec_to_time_t(ctime);
		return 0;
	}

	/* If the path is not on a share (it is a workgroup or a server),
	 * then cli_qpathinfo2 obviously fails. Return some fake information
	 * about the directory.
	 */
	if (   *srv->server_name == 0
	    || *srv->share_name == 0 
	    || (stricmp(srv->share_name,"IPC$") == 0)
	   ) 
	{
	    debuglocal(4,"getattr not a share.\n");
	    *(time_t *)&finfo->btime = time (NULL);
	    *(time_t *)&finfo->atime = time (NULL);
	    *(time_t *)&finfo->mtime = time (NULL);
	    *(time_t *)&finfo->ctime = time (NULL);
	    finfo->size = 0;
	    finfo->easize = 0;
	    finfo->attr = aDIR;
	    return 0;
	}
	
	/* if this is NT then don't bother with the getatr */
	if (smb1cli_conn_capabilities(cli->conn) & CAP_NT_SMBS/* && !(smb1cli_conn_capabilities(cli->conn) & CAP_NOPATHINFO2)*/) 
	{
		int ret = cli_errno(cli);
		// cli_qpathinfo* reports EINVAL when path of given file not exists
		// thus there is no real situation when EINVAL should be returned to 
		// client at this point, we just replace it to ENOTDIR
		if (ret == EINVAL)
		{
			ret = ENOTDIR;
		}
		return maperror(ret);
	}

	if (NT_STATUS_IS_OK(cli_getatr(cli, finfo->fname, (uint32_t*) &finfo->attr, &finfo->size, (time_t *)&finfo->mtime)))
	{
//debuglocal(2,("gotattr1 %08x <%s>\n", finfo->attr, finfo->fname));
		finfo->btime = finfo->btime;  
		finfo->atime = finfo->atime;  //was mtime
		finfo->mtime -= get_time_zone(finfo->mtime);
		finfo->ctime = finfo->ctime;  //was mtime
		return 0;
	}
	return os2cli_errno(cli);
}

/***************************************************** 
try to do a QPATHINFO and if that fails then do a getatr
this is needed because win95 sometimes refuses the qpathinfo
*******************************************************/
int _System smbwrp_fgetattr(cli_state * cli, smbwrp_file *file, smbwrp_fileinfo *finfo)
{
	struct timespec btime;
	struct timespec atime;
	struct timespec mtime;
	struct timespec ctime;
	SMB_INO_T ino = 0;
	NTSTATUS status;

	if (!cli || !file || !finfo) 
	{
		return maperror(EINVAL);
	}

	strncpy(finfo->fname, file->fname, sizeof(finfo->fname) - 1);
	if (!NT_STATUS_IS_OK(cli_qfileinfo_basic(cli, file->fd, 
			   (uint32_t*) &finfo->attr, (off_t *)&finfo->size, &btime, &atime, &mtime, &ctime,
			   &ino)))
	{
		return os2cli_errno(cli);
	}
	else
	{
		finfo->btime = convert_timespec_to_time_t(btime);
		finfo->atime = convert_timespec_to_time_t(atime);
		finfo->mtime = convert_timespec_to_time_t(mtime);
		finfo->ctime = convert_timespec_to_time_t(ctime);
	}

	return 0;
}

// =============================DIRECTORY ROUTINES============================
														
/***************************************************** 
add a entry to a directory listing
*******************************************************/
static NTSTATUS smbwrp_dir_add(smbwrp_fileinfo *finfo, const char *mask, void *state)
{
	if (state && finfo)
	{
		filelist_state * st  = (filelist_state *)state;
		char fullname[ _MAX_PATH] = {0};
		debuglocal(8,"adding <%s> %d %d %d\n", finfo->fname, sizeof(st->finfo), st->datalen, sizeof(st->finfo.fname));
		memcpy(&st->finfo, finfo, sizeof(st->finfo));
		strncpy(fullname, st->dir, sizeof(fullname) - 1);
		strncat(fullname, finfo->fname, sizeof(fullname) - strlen(fullname) -1);
		strncpy(st->finfo.fname, fullname, sizeof(st->finfo.fname) - 1);
		st->finfo.fname[sizeof(st->finfo.fname) - 1] = 0;
		getfindinfoL( st->pConn, st->plist, &st->finfo, st->ulAttribute, st->dir_mask);
	}
	return NT_STATUS_OK;
}

static void smbwrp_special_add(const char * name, void * state)
{
	smbwrp_fileinfo finfo = {0};

	if (!name)
	{
		return;
	}

	ZERO_STRUCT(finfo);

	strncpy(finfo.fname, name, sizeof(finfo.fname) - 1);
	finfo.attr = aRONLY | aDIR;

	smbwrp_dir_add(&finfo, NULL, state);
}

static void smbwrp_printjob_add(struct print_job_info *job, void * state)
{
	smbwrp_fileinfo finfo = {0};

	ZERO_STRUCT(finfo);

//printf("Printjob <%s>\n", job->name);

	strncpy(finfo.fname, job->name, sizeof(finfo.fname) - 1);
	finfo.mtime = job->t - get_time_zone(job->t);
	finfo.atime = finfo.atime; //was mtime
	finfo.ctime = finfo.ctime; //was mtime
	finfo.btime = finfo.btime; //was mtime
	finfo.attr = aRONLY;
	finfo.size = job->size;

	smbwrp_dir_add(&finfo, NULL, state);
}

static void smbwrp_share_add(const char *share, uint32_t type, 
			   const char *comment, void *state)
{
	smbwrp_fileinfo finfo = {0};

	// strip administrative names and printers from list
	if (type == STYPE_PRINTQ || strcmp(share,"IPC$") == 0) return;

	ZERO_STRUCT(finfo);

	strncpy(finfo.fname, share, sizeof(finfo.fname) - 1);
	finfo.attr = aRONLY | aDIR;	

	smbwrp_dir_add(&finfo, NULL, state);
}

struct cli_list_sync_state {
	const char *mask;
	uint32_t attribute;
	NTSTATUS (*fn)(smbwrp_fileinfo *finfo,
		       const char *mask,
		       void *private_data);
	void *private_data;
	void *dircachectx;
	NTSTATUS status;
	bool processed_file;
};

/****************************************************************************
 Modified from cli_list_sync_cb() in source3/libsmb/clilist.c
****************************************************************************/
static void list_files_sync_cb(struct tevent_req *subreq)
{
	struct cli_list_sync_state *state =
		tevent_req_callback_data_void(subreq);
	struct file_info *finfo;
	smbwrp_fileinfo wrpfinfo;
	bool ok;

	state->status = cli_list_recv(subreq, talloc_tos(), &finfo);
	/* No TALLOC_FREE(subreq), we get here more than once */

	if (NT_STATUS_EQUAL(state->status, NT_STATUS_RETRY)) {
		/*
		 * The lowlevel SMB call was rearmed, we'll get back
		 * here when it's done.
		 */
		state->status = NT_STATUS_OK;
		return;
	}

	if (!NT_STATUS_IS_OK(state->status)) {
		return;
	}

	ok = dir_check_ftype(finfo->attr, state->attribute);
	if (!ok) {
		/*
		 * Only process if attributes match.  On SMB1 server
		 * does this, so on SMB2 we need to emulate in the
		 * client.
		 *
		 * https://bugzilla.samba.org/show_bug.cgi?id=10260
		 */
		TALLOC_FREE(finfo);
		return;
	}

	//as samba and this client have different finfo, we need to convert
	memset(&wrpfinfo, 0, sizeof(wrpfinfo));
	wrpfinfo.size = finfo[0].size;
	wrpfinfo.attr = finfo[0].attr;
	wrpfinfo.btime = convert_timespec_to_time_t(finfo[0].btime_ts);
	wrpfinfo.atime = convert_timespec_to_time_t(finfo[0].atime_ts);
	wrpfinfo.mtime = convert_timespec_to_time_t(finfo[0].mtime_ts);
	wrpfinfo.ctime = convert_timespec_to_time_t(finfo[0].ctime_ts);
	wrpfinfo.easize = -1;
	strncpy(wrpfinfo.fname, finfo[0].name, sizeof(wrpfinfo.fname) -1);

	state->status = state->fn(&wrpfinfo, state->mask, state->private_data);
	// Also add the entry to the cache.
	dircache_write_entry(state->dircachectx, &wrpfinfo);

	state->processed_file = true;
	TALLOC_FREE(finfo);
}

/****************************************************************************
 Do a directory listing, calling fn on each file found.
 Modified from cli_list() in source3/libsmb/clilist.c
****************************************************************************/
static NTSTATUS list_files(struct cli_state *cli, const char *mask, uint16_t attribute,
		  NTSTATUS (*fn)(smbwrp_fileinfo *, 
				 const char *mask,
				 void *private_date),
		  void *private_data)
{
	TALLOC_CTX *frame = NULL;
	struct cli_list_sync_state state = {
		.mask = mask,
		.attribute = attribute,
		.fn = fn,
		.private_data = private_data,
	};
	struct tevent_context *ev;
	struct tevent_req *req;
	NTSTATUS status = NT_STATUS_NO_MEMORY;
	uint16_t info_level;
	enum protocol_types proto = smbXcli_conn_protocol(cli->conn);
	int num_finfo;

	/* Try to get the listing from cache. */
	if (dircache_list_files(fn, state.private_data, &num_finfo))
	{
		/* Got from cache. */
		return(NT_STATUS_OK);
	}

	frame = talloc_stackframe();

	if (smbXcli_conn_has_async_calls(cli->conn)) {
		/*
		 * Can't use sync call while an async call is in flight
		 */
		status = NT_STATUS_INVALID_PARAMETER;
		goto fail;
	}
	ev = samba_tevent_context_init(frame);
	if (ev == NULL) {
		goto fail;
	}

	if (proto >= PROTOCOL_SMB2_02) {
		info_level = SMB2_FIND_ID_BOTH_DIRECTORY_INFO;
	} else {
		info_level = (smb1cli_conn_capabilities(cli->conn) & CAP_NT_SMBS)
			? SMB_FIND_FILE_BOTH_DIRECTORY_INFO : SMB_FIND_INFO_STANDARD;
	}
	req = cli_list_send(frame, ev, cli, mask, attribute, info_level);
	if (req == NULL) {
		goto fail;
	}
	tevent_req_set_callback(req, list_files_sync_cb, &state);

	/* Init cache - don't know number of files so init with 128 */
	state.dircachectx = dircache_write_begin(state.private_data, 128);

	if (!tevent_req_poll_ntstatus(req, ev, &status)) {
		goto fail;
	}

	status = state.status;

	if (NT_STATUS_EQUAL(status, NT_STATUS_NO_MORE_FILES)) {
		status = NT_STATUS_OK;
	}

	if (NT_STATUS_IS_OK(status) && !state.processed_file) {
		status = NT_STATUS_NO_SUCH_FILE;
	}

 fail:
	if (state.dircachectx != NULL) {
		if (NT_STATUS_IS_OK(status)) {
			dircache_write_end(state.dircachectx);
		} else {
			/* Don't cache a partial or failed listing. */
			dircache_write_abort(state.dircachectx);
		}
	}
	TALLOC_FREE(frame);
	return status;
}

/***************************************************** 
open a directory on the server
*******************************************************/
int _System smbwrp_filelist(smbwrp_server *srv, cli_state * cli, filelist_state * state)
{
	NTSTATUS status;

	if (!srv || !cli || !state || !*state->mask)
	{
		return maperror(EINVAL);
	}
	debuglocal(1,"Filelist <%s> on master <%s> wgrp <%s> server <%s> share <%s> clidev <%s>\n", state->mask, srv->master, srv->workgroup, srv->server_name, srv->share_name, cli->dev);
	if (*srv->workgroup == 0 && *srv->server_name == 0) 
	{
		smbwrp_special_add(".", state);
		smbwrp_special_add("..", state);
		cli_NetServerEnum(cli, srv->master, SV_TYPE_DOMAIN_ENUM,
				   smbwrp_share_add, state);
	} else 
	if (*srv->server_name == 0) 
	{
		smbwrp_special_add(".", state);
		smbwrp_special_add("..", state);

		cli_NetServerEnum(cli, srv->workgroup, SV_TYPE_ALL,
				   smbwrp_share_add, state);
	} else 
	if (*srv->share_name == 0 || (stricmp(srv->share_name,"IPC$") == 0)) 
	{
		smbwrp_special_add(".", state);
		smbwrp_special_add("..", state);

		if (net_share_enum_rpc(cli, smbwrp_share_add, state) < 0 &&
			    cli_RNetShareEnum(cli,smbwrp_share_add, state) < 0) 
		{
			return os2cli_errno(cli);
		}
	} else {
		status = list_files(cli, state->mask, aHIDDEN|aSYSTEM|aDIR, 
			     smbwrp_dir_add, state);
		if (!NT_STATUS_IS_OK(status))

		{									      
			return os2cli_errno(cli);
		}
	}																		
	return 0;
}

/***************************************************** 
a wrapper for chdir()
*******************************************************/
int _System smbwrp_chdir(smbwrp_server *srv, cli_state * cli, char *fname)
{
	unsigned short mode = aDIR;
	smbwrp_fileinfo finfo = {0};
	if (!cli || !fname) 
	{
		return maperror(EINVAL);
	}

	strncpy(finfo.fname, fname, sizeof(finfo.fname) - 1);
	if (smbwrp_getattr(srv, cli, &finfo)) 
	{
		return os2cli_errno(cli);
	}

	if (!(finfo.attr & aDIR)) {
		return maperror(ENOTDIR);
	}

	return 0;
}


/***************************************************** 
a wrapper for mkdir()
*******************************************************/
int _System smbwrp_mkdir(cli_state * cli, char *fname)
{
	if (!cli || !fname) 
	{
		return maperror(EINVAL);
	}

	if (!NT_STATUS_IS_OK(cli_mkdir(cli, fname)))
	{
		return os2cli_errno(cli);
	}
	return 0;
}

/***************************************************** 
a wrapper for rmdir()
*******************************************************/
int _System smbwrp_rmdir(cli_state * cli, char *fname)
{
	if (!cli || !fname) 
	{
		return maperror(EINVAL);
	}

	if (!NT_STATUS_IS_OK(cli_rmdir(cli, fname)))
	{
		return os2cli_errno(cli);
	}
	return 0;
}

/***************************************************** 
set EA for a path
*******************************************************/
int _System smbwrp_setea(cli_state * cli, char *fname, char * name, unsigned char * value, int size)
{
	if (!cli || !fname || !name) 
	{
		return maperror(EINVAL);
	}
	if (!NT_STATUS_IS_OK(cli_set_ea_path(cli, fname, name, value, size)))
	{
		return os2cli_errno(cli);
	}
	return 0;
}

/***************************************************** 
set EA for a file
*******************************************************/
int _System smbwrp_fsetea(cli_state * cli, smbwrp_file *file, char * name, unsigned char * value, int size)
{
	if (!cli || !file || !name) 
	{
		return maperror(EINVAL);
	}
	if (!NT_STATUS_IS_OK(cli_set_ea_fnum(cli, file->fd, name, value, size)))
	{
		return os2cli_errno(cli);
	}
	return 0;
}


#pragma pack(1)
typedef struct _FEA	 /* fea */
{
	 unsigned char fEA;	   /* flags			      */
	 unsigned char cbName;	/* name length not including NULL */
	 unsigned short cbValue;     /* value length */
} FEA;

typedef struct _FEALIST     /* feal */
{
	unsigned long cbList;       /* total bytes of structure including full list */
	FEA list[1];	/* variable length FEA structures */
} FEALIST;
#pragma pack()

static int unilistea(cli_state * cli, char *fname, void * buffer, unsigned long size)
{
	int i;
	unsigned long gotsize = sizeof(unsigned long);
	size_t num_eas;
	struct ea_struct *ea_list = NULL;
	TALLOC_CTX *mem_ctx;
	FEA * p;
	FEALIST * pfealist;
	char * q;

	mem_ctx = talloc_init("%d: ealist", _gettid());
	pfealist = (FEALIST *)buffer;
	pfealist->cbList = 0;

	if (!NT_STATUS_IS_OK(cli_get_ea_list_path(cli, fname, mem_ctx, &num_eas, &ea_list)))
	{
		talloc_destroy(mem_ctx);
		return os2cli_errno(cli);
	}

	debuglocal(4,"num_eas = %d\n", num_eas);

	// we will count that os/2 max EA size for file is 64kb
	p = pfealist->list;
	for (i = 0; i < num_eas; i++) 
	{
		int namelen = strlen(ea_list[i].name);
		debuglocal(4, "%d Got EA <%s> with namelen %d, size %d. Gross %d. Buf %d\n", i, ea_list[i].name, namelen, ea_list[i].value.length, gotsize, size);
		if (namelen > 0xFF || ea_list[i].value.length > 0xFFFF)
		{
			debuglocal(4, "Skip EA <%s> with namelen %d, size %d\n", ea_list[i].name, namelen, ea_list[i].value.length);
			continue;
		}
		gotsize += sizeof(FEA) + namelen + ea_list[i].value.length + 1;
		if (gotsize <= size)
		{
			p->fEA = 0;
			p->cbName = namelen;
			p->cbValue = ea_list[i].value.length;
			q = (char *)(p + 1);
			strncpy(q, ea_list[i].name, namelen + 1);
			q += namelen + 1;
			memcpy(q, ea_list[i].value.data, ea_list[i].value.length);
			p = (FEA *)(q + ea_list[i].value.length);
		}
	}
	pfealist->cbList = gotsize;

	talloc_destroy(mem_ctx);
	if (gotsize > size)
	{
		/* Buffer too small: cbList holds the required size, the list is incomplete. */
		return ERROR_BUFFER_OVERFLOW;
	}
	return 0;
}

/***************************************************** 
lists EA of a path
*******************************************************/
int _System smbwrp_listea(cli_state * cli, char *fname, void * buffer, unsigned long size)
{
	if (!cli || !fname || !buffer)
	{
		return maperror(EINVAL);
	}

	debuglocal(4,"EAList for <%s>\n", fname);
	return unilistea(cli, fname, buffer, size);
}

/***************************************************** 
lists EA of a file
*******************************************************/
int _System smbwrp_flistea(cli_state * cli, smbwrp_file *file, void * buffer, unsigned long size)
{
	if (!cli || !file || !buffer)
	{
		return maperror(EINVAL);
	}

	debuglocal(4,"FEALIst for <%s>\n", file->fname);
	return unilistea(cli, file->fname, buffer, size);
}

/****************************************************************************
Check the space on a device.
****************************************************************************/
int _System smbwrp_dskattr(cli_state * cli, FSALLOCATE *pfsa)
{
	uint64_t total, bsize, avail;

	if (!cli || !pfsa)
	{
		return maperror(EINVAL);
	}

	if (!NT_STATUS_IS_OK(cli_disk_size(cli, "", &bsize, &total, &avail))) 
	{
		return os2cli_errno(cli);
	}

	debuglocal(4,"\n\t\t%" PRIu64
		" blocks of size %" PRIu64
		". %" PRIu64 " blocks available\n",
		total, bsize, avail);

	/*
	 * FSALLOCATE: cbSector is a USHORT, cSectorUnit/cUnit/cUnitAvail are ULONGs.
	 * Total bytes = cUnit * cSectorUnit * cbSector.
	 */
	{
		uint64_t sector = bsize ? bsize : 512;
		uint64_t spu = 1;   /* sectors per allocation unit */
		uint64_t scale;

		/* Split large block sizes so the sector size fits in a USHORT. */
		while (sector > 0xFFFF && (sector % 2) == 0)
		{
			sector /= 2;
			spu *= 2;
		}
		if (sector > 0xFFFF)
		{
			/* Odd, huge block size - fall back to 512 byte sectors. */
			total = total * sector / 512;
			avail = avail * sector / 512;
			sector = 512;
		}

		/* Scale the unit count so it fits in a ULONG. */
		scale = (total + 0xFFFFFFFEull) / 0xFFFFFFFFull;
		if (scale > 1)
		{
			total /= scale;
			avail /= scale;
			spu *= scale;
		}

		pfsa->cSectorUnit = (unsigned long)spu;
		pfsa->cUnit = (unsigned long)total;
		pfsa->cUnitAvail = (unsigned long)avail;
		pfsa->cbSector = (unsigned short)sector;
	}

	return 0;
}

/***************************************************** 
Send an echo to the server to confirm it is still alive
*******************************************************/
int _System smbwrp_echo(cli_state * cli)
{
	unsigned char garbage[16];
	NTSTATUS status;
	if (!cli)
	{
		return maperror(EINVAL);
	}
	/* Ping the server to keep the connection alive using SMBecho. */
	memset(garbage, 0xf0, sizeof(garbage));
	unsigned int old_timeout = cli->timeout;
	cli->timeout = 2000;// we don't want to wait 20 seconds
	status = cli_echo(cli, 1, data_blob_const(garbage, sizeof(garbage)));
	cli->timeout = old_timeout; // reset back to previous value
	if (NT_STATUS_IS_OK(status)) {
		return 0;
	} else {
		debuglocal(4," cli_echo failed: %s\n", nt_errstr(status));
		return -1;
	}
}
