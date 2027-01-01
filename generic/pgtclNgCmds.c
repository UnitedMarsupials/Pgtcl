/*-------------------------------------------------------------------------
 *
 * pgtclNgCmds.c
 *
 *	Commands known from PGTCL-NG, the other descendant of the original
 *	pgtcl, for the sake of the programs written for it.  Their interface
 *	is the one described in the manual of PGTCL-NG by L Bayuk:
 *
 *		https://sourceforge.net/projects/pgtclng/
 *
 *	Commands existing in both, but behaving differently, such as
 *	pg_escape_string or pg_exec_prepared, are left alone.
 *
 *-------------------------------------------------------------------------
 */

#include <limits.h>
#include <string.h>
#include <libpq-fe.h>

#include "pgtclCmds.h"
#include "pgtclId.h"
#include "libpq/libpq-fs.h"		/* large-object interface */

/* The parameters of a query, the way libpq wants them */
typedef struct
{
	int			count;
	int			resultFormat;	/* 0 for text, 1 for binary */
	Oid		   *types;
	int		   *formats;
	int		   *lengths;
	const char **values;
	char	  **strings;		/* those of the values we have to free */
}	QueryParams;

/*
 * Check the number of arguments and find the connection, which is always the
 * first of them.
 */
static PGconn *
get_conn(Tcl_Interp *interp, int objc, Tcl_Obj *const objv[], int wanted,
		 const char *usage, Pg_ConnectionId **connidPtr)
{
	if (objc != wanted)
	{
		Tcl_WrongNumArgs(interp, 1, objv, usage);
		return NULL;
	}
	return PgGetConnectionId(interp, Tcl_GetString(objv[1]), connidPtr);
}

/* Is the connection free for another query? */
static int
check_idle(Tcl_Interp *interp, Pg_ConnectionId *connid)
{
	if (connid->res_copyStatus != RES_COPY_NONE)
	{
		Tcl_SetResult(interp, "Attempt to query while COPY in progress", TCL_STATIC);
		return TCL_ERROR;
	}
	return TCL_OK;
}

/* The same for the commands, which wait for the result themselves */
static int
check_idle_sync(Tcl_Interp *interp, Pg_ConnectionId *connid)
{
	if (connid->callbackPtr || connid->callbackInterp)
	{
		Tcl_SetResult(interp, "Attempt to query while waiting for callback", TCL_STATIC);
		return TCL_ERROR;
	}
	return check_idle(interp, connid);
}

/* Set the result to a string from libpq, or to nothing, if there is none */
static int
set_string_result(Tcl_Interp *interp, const char *string)
{
	char *utf;

	if (string == NULL)
		return TCL_OK;
	utf = makeUTFString(interp, string, -1);
	if (utf == NULL)
		return TCL_ERROR;
	Tcl_SetObjResult(interp, Tcl_NewStringObj(utf, -1));
	ckfree(utf);
	return TCL_OK;
}

/* Hand the result of a query over to the script */
static int
set_query_result(Tcl_Interp *interp, Pg_ConnectionId *connid,
				 const char *connString, PGresult *result, int binary)
{
	int			rId;
	ExecStatusType status;

	connid->sql_count++;

	/* Transfer any notify events from libpq to Tcl event queue. */
	PgNotifyTransferEvents(connid);

	if (result == NULL)
	{
		report_connection_error(interp, connid->conn);
		PgCheckConnectionState(connid);
		return TCL_ERROR;
	}

	if (PgSetResultId(interp, connString, result, &rId) != TCL_OK)
	{
		PQclear(result);
		return TCL_ERROR;
	}
	connid->resultids[rId]->binary = binary;

	status = PQresultStatus(result);
	if (status == PGRES_COPY_IN || status == PGRES_COPY_OUT)
	{
		connid->res_copyStatus = RES_COPY_INPROGRESS;
		connid->res_copy = rId;
	}
	return TCL_OK;
}

/**********************************
 * Information about the connection.  All of it is known to libpq already,
 * nothing is asked from the server.
 *
 * syntax:
 *	pg_backend_pid connection
 *	pg_server_version connection
 *	pg_parameter_status connection parameter
 *	pg_transaction_status connection
 *
 * pg_dbinfo offers the same, but words the transaction status differently.
 **********************************/
int
Pg_backend_pid(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	PGconn	   *conn = get_conn(interp, objc, objv, 2, "connection", NULL);

	if (conn == NULL)
		return TCL_ERROR;
	Tcl_SetObjResult(interp, Tcl_NewIntObj(PQbackendPID(conn)));
	return TCL_OK;
}

int
Pg_server_version(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	PGconn	   *conn = get_conn(interp, objc, objv, 2, "connection", NULL);

	if (conn == NULL)
		return TCL_ERROR;
	Tcl_SetObjResult(interp, Tcl_NewIntObj(PQserverVersion(conn)));
	return TCL_OK;
}

int
Pg_parameter_status(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	PGconn	   *conn = get_conn(interp, objc, objv, 3, "connection parameter", NULL);

	if (conn == NULL)
		return TCL_ERROR;
	return set_string_result(interp, PQparameterStatus(conn, Tcl_GetString(objv[2])));
}

int
Pg_transaction_status(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	PGconn	   *conn = get_conn(interp, objc, objv, 2, "connection", NULL);
	char	   *status;

	if (conn == NULL)
		return TCL_ERROR;

	switch (PQtransactionStatus(conn))
	{
		case PQTRANS_IDLE:
			status = "IDLE";
			break;
		case PQTRANS_ACTIVE:
			status = "ACTIVE";
			break;
		case PQTRANS_INTRANS:
			status = "INTRANS";
			break;
		case PQTRANS_INERROR:
			status = "INERROR";
			break;
		default:
			status = "UNKNOWN";
	}
	Tcl_SetResult(interp, status, TCL_STATIC);
	return TCL_OK;
}

/*
 * Convert an argument for libpq, which takes null-terminated strings: one with
 * a null character inside would be silently truncated, so it is an error.
 * Tcl represents the character as two bytes.
 */
static char *
external_string(Tcl_Interp *interp, Tcl_Obj *obj)
{
	const char *string = Tcl_GetString(obj);

	if (strstr(string, "\300\200") != NULL)
	{
		Tcl_SetResult(interp, "Null characters are not allowed here", TCL_STATIC);
		return NULL;
	}
	return makeExternalString(interp, string, -1);
}

/**********************************
 * Quote a string for use in a query, either as a literal or as an identifier.
 * The result includes the quotes.
 *
 * syntax:
 *	pg_escape_literal connection string
 *	pg_escape_identifier connection string
 **********************************/
static int
escape_string(Tcl_Interp *interp, int objc, Tcl_Obj *const objv[],
			  char *(*escape)(PGconn *, const char *, size_t))
{
	PGconn	   *conn = get_conn(interp, objc, objv, 3, "connection string", NULL);
	char	   *string;
	char	   *escaped;
	int			code;

	if (conn == NULL)
		return TCL_ERROR;

	string = external_string(interp, objv[2]);
	if (string == NULL)
		return TCL_ERROR;
	escaped = escape(conn, string, strlen(string));
	ckfree(string);

	if (escaped == NULL)
	{
		report_connection_error(interp, conn);
		return TCL_ERROR;
	}
	code = set_string_result(interp, escaped);
	PQfreemem(escaped);
	return code;
}

int
Pg_escape_literal(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	return escape_string(interp, objc, objv, PQescapeLiteral);
}

int
Pg_escape_identifier(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	return escape_string(interp, objc, objv, PQescapeIdentifier);
}

/**********************************
 * pg_encrypt_password
 * Encrypt a password the way ALTER USER ... PASSWORD would with
 * password_encryption set to md5.
 *
 * syntax:
 *	pg_encrypt_password password username
 **********************************/
int
Pg_encrypt_password(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	char	   *password;
	char	   *user;
	char	   *encrypted = NULL;
	int			code;

	if (objc != 3)
	{
		Tcl_WrongNumArgs(interp, 1, objv, "password username");
		return TCL_ERROR;
	}

	password = external_string(interp, objv[1]);
	if (password == NULL)
		return TCL_ERROR;
	user = external_string(interp, objv[2]);
	if (user == NULL)
	{
		ckfree(password);
		return TCL_ERROR;
	}
	encrypted = PQencryptPassword(password, user);
	ckfree(password);
	ckfree(user);

	if (encrypted == NULL)
	{
		Tcl_SetResult(interp, "Failed to encrypt the password", TCL_STATIC);
		return TCL_ERROR;
	}
	code = set_string_result(interp, encrypted);
	PQfreemem(encrypted);
	return code;
}

/**********************************
 * Get a result describing a prepared statement or a cursor.  It has no rows,
 * but pg_result can tell the columns, and the parameters of the statement.
 *
 * syntax:
 *	pg_describe_prepared connection statementName
 *	pg_describe_cursor connection cursorName
 **********************************/
static int
describe(Tcl_Interp *interp, int objc, Tcl_Obj *const objv[], const char *usage,
		 PGresult *(*describer)(PGconn *, const char *))
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, 3, usage, &connid);
	PGresult   *result;
	char	   *name;

	if (conn == NULL || check_idle_sync(interp, connid) != TCL_OK)
		return TCL_ERROR;

	name = external_string(interp, objv[2]);
	if (name == NULL)
		return TCL_ERROR;
	result = describer(conn, name);
	ckfree(name);

	return set_query_result(interp, connid, Tcl_GetString(objv[1]), result, 0);
}

int
Pg_describe_prepared(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	return describe(interp, objc, objv, "connection statementName", PQdescribePrepared);
}

int
Pg_describe_cursor(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	return describe(interp, objc, objv, "connection cursorName", PQdescribePortal);
}

static void
free_params(QueryParams *params)
{
	int			i;

	if (params->strings != NULL)
	{
		for (i = 0; i < params->count; i++)
			if (params->strings[i] != NULL)
				ckfree(params->strings[i]);
		ckfree((void *)params->strings);
	}
	if (params->types != NULL)
		ckfree((void *)params->types);
	if (params->formats != NULL)
		ckfree((void *)params->formats);
	if (params->lengths != NULL)
		ckfree((void *)params->lengths);
	if (params->values != NULL)
		ckfree((void *)params->values);
}

/* Any word starting with B means binary, all others mean text */
static int
is_binary(Tcl_Obj *format)
{
	return *Tcl_GetString(format) == 'B';
}

/*
 * Parse the arguments, which pg_exec_params and pg_sendquery_params have
 * after the query:
 *
 *	resultFormats argFormats argTypes ?param...?
 *
 * After TCL_OK the caller must call free_params().
 */
static int
parse_params(Tcl_Interp *interp, int objc, Tcl_Obj *const objv[], QueryParams *params)
{
	Tcl_Obj   **words;
	Tcl_Size	nWords;
	int			i;

	memset(params, 0, sizeof *params);

	/* libpq can not mix the formats of the columns */
	if (Tcl_ListObjGetElements(interp, objv[0], &nWords, &words) != TCL_OK)
		return TCL_ERROR;
	for (i = 0; i < nWords; i++)
	{
		if (i > 0 && is_binary(words[i]) != params->resultFormat)
		{
			Tcl_SetResult(interp, "Mixed result formats are not supported", TCL_STATIC);
			return TCL_ERROR;
		}
		params->resultFormat = is_binary(words[i]);
	}

	params->count = objc - 3;
	if (params->count > 0)
	{
		params->types = (Oid *)ckalloc(params->count * sizeof(Oid));
		params->formats = (int *)ckalloc(params->count * sizeof(int));
		params->lengths = (int *)ckalloc(params->count * sizeof(int));
		params->values = (const char **)ckalloc(params->count * sizeof(char *));
		params->strings = (char **)ckalloc(params->count * sizeof(char *));
		memset(params->strings, 0, params->count * sizeof(char *));
	}

	/* None, one for all, or one for each */
	if (Tcl_ListObjGetElements(interp, objv[1], &nWords, &words) != TCL_OK)
		goto error;
	if (nWords > 1 && nWords != params->count)
	{
		Tcl_SetResult(interp, "The numbers of parameters and of their formats differ", TCL_STATIC);
		goto error;
	}
	for (i = 0; i < params->count; i++)
		params->formats[i] = nWords > 0 && is_binary(words[nWords > 1 ? i : 0]);

	/* None, or one for each */
	if (Tcl_ListObjGetElements(interp, objv[2], &nWords, &words) != TCL_OK)
		goto error;
	if (nWords > 0 && nWords != params->count)
	{
		Tcl_SetResult(interp, "The numbers of parameters and of their types differ", TCL_STATIC);
		goto error;
	}
	for (i = 0; i < params->count; i++)
	{
		Tcl_WideInt type = 0;

		if (nWords > 0 && Tcl_GetWideIntFromObj(interp, words[i], &type) != TCL_OK)
			goto error;
		if (type < 0 || type > OID_MAX)
		{
			Tcl_SetResult(interp, "The type of a parameter is not a valid OID", TCL_STATIC);
			goto error;
		}
		params->types[i] = (Oid) type;
	}

	for (i = 0; i < params->count; i++)
	{
		Tcl_Obj    *param = objv[3 + i];

		if (params->formats[i])
		{
			Tcl_Size	length = 0;

			/* Tcl 9 returns NULL for strings with characters above U+00FF */
			params->values[i] = (char *)Tcl_GetByteArrayFromObj(param, &length);
			if (params->values[i] == NULL || length > INT_MAX)
			{
				Tcl_SetObjResult(interp,
					Tcl_ObjPrintf("Parameter %d is not binary, or too long", i + 1));
				goto error;
			}
			params->lengths[i] = (int) length;
		}
		else
		{
			params->strings[i] = external_string(interp, param);
			if (params->strings[i] == NULL)
				goto error;
			params->values[i] = params->strings[i];
			params->lengths[i] = 0;		/* ignored for text */
		}
	}
	return TCL_OK;

error:
	free_params(params);
	return TCL_ERROR;
}

#define PARAMS_USAGE "connection queryString resultFormats argFormats argTypes ?param...?"

/**********************************
 * pg_exec_params
 * Execute a query with parameters, either of which, as well as the result,
 * may be binary.
 *
 * syntax:
 *	pg_exec_params connection query resultFormats argFormats argTypes ?param...?
 *
 * The formats are TEXT (the default) or BINARY: one for everything or a list
 * with one for each column or parameter.  The types are a list of OIDs, zero
 * meaning unknown, or empty.
 *
 * The return result is either an error message or a handle for a query
 * result.  Values of a binary result are returned as byte arrays.
 **********************************/
int
Pg_exec_params(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, objc < 6 ? 6 : objc, PARAMS_USAGE, &connid);
	PGresult   *result;
	QueryParams params;
	char	   *query;

	if (conn == NULL || check_idle_sync(interp, connid) != TCL_OK)
		return TCL_ERROR;

	query = external_string(interp, objv[2]);
	if (query == NULL)
		return TCL_ERROR;
	if (parse_params(interp, objc - 3, objv + 3, &params) != TCL_OK)
	{
		ckfree(query);
		return TCL_ERROR;
	}

	result = PQexecParams(conn, query, params.count, params.types, params.values,
						  params.lengths, params.formats, params.resultFormat);
	ckfree(query);
	free_params(&params);

	return set_query_result(interp, connid, Tcl_GetString(objv[1]), result,
							params.resultFormat);
}

/**********************************
 * pg_sendquery_params
 * The same as pg_exec_params, but without waiting for the result.  Use
 * pg_getresult to get that.
 *
 * syntax:
 *	pg_sendquery_params connection query resultFormats argFormats argTypes ?param...?
 *
 * the return result is either an error message or nothing, indicating the
 * command was dispatched.
 **********************************/
int
Pg_sendquery_params(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, objc < 6 ? 6 : objc, PARAMS_USAGE, &connid);
	QueryParams params;
	char	   *query;
	int			sent;

	if (conn == NULL || check_idle(interp, connid) != TCL_OK)
		return TCL_ERROR;

	query = external_string(interp, objv[2]);
	if (query == NULL)
		return TCL_ERROR;
	if (parse_params(interp, objc - 3, objv + 3, &params) != TCL_OK)
	{
		ckfree(query);
		return TCL_ERROR;
	}

	sent = PQsendQueryParams(conn, query, params.count, params.types, params.values,
							 params.lengths, params.formats, params.resultFormat);
	ckfree(query);
	free_params(&params);

	connid->sql_count++;

	/* Transfer any notify events from libpq to Tcl event queue. */
	PgNotifyTransferEvents(connid);

	if (!sent)
	{
		report_connection_error(interp, conn);
		PgCheckConnectionState(connid);
		return TCL_ERROR;
	}
	connid->binaryPending = params.resultFormat;
	return TCL_OK;
}

/**********************************
 * pg_result_callback
 * Evaluate a script, once the result of an asynchronous query is ready.
 *
 * syntax:
 *	pg_result_callback connection ?callback?
 *
 * Set the callback first, then send the query.  The callback is used once,
 * and has to fetch the results with pg_getresult.  That command, if called
 * before, removes the callback, and so does pg_cancelrequest.  Without the
 * second argument any existing callback is removed.
 **********************************/
int
Pg_result_callback(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;

	if (get_conn(interp, objc, objv, objc == 2 ? 2 : 3, "connection ?callback?", &connid) == NULL)
		return TCL_ERROR;

	PgClearResultCallback(connid);
	if (objc == 3)
	{
		/* Start the notify event source if it isn't already running */
		PgStartNotifyEventSource(connid);
		PgSetResultCallback(connid, interp, objv[2]);
	}
	return TCL_OK;
}

static void
release_interp(ClientData clientData)
{
	Tcl_Release(clientData);
}

/*
 * Called by libpq for each notice or warning from the server.  This happens
 * in the middle of other commands, so the state of the interpreter has to be
 * preserved.  Errors of the handler are ignored.
 */
static void
PgNoticeProcessor(void *arg, const char *message)
{
	Pg_ConnectionId *connid = (Pg_ConnectionId *) arg;
	Tcl_Interp *interp = connid->noticeInterp;
	Tcl_InterpState state;
	Tcl_Obj    *command;
	char	   *utf;

	/* The interpreter with the handler is gone: do what libpq does by default */
	if (interp == NULL)
	{
		fputs(message, stderr);
		return;
	}

	if (connid->noticeCommand == NULL || Tcl_InterpDeleted(interp))
		return;

	Tcl_Preserve((ClientData) interp);
	state = Tcl_SaveInterpState(interp, TCL_OK);

	utf = makeUTFString(interp, message, -1);
	if (utf != NULL)
	{
		command = Tcl_DuplicateObj(connid->noticeCommand);
		Tcl_IncrRefCount(command);
		if (Tcl_ListObjAppendElement(interp, command, Tcl_NewStringObj(utf, -1)) == TCL_OK)
			Tcl_EvalObjEx(interp, command, TCL_EVAL_GLOBAL);
		Tcl_DecrRefCount(command);
		ckfree(utf);
	}

	Tcl_RestoreInterpState(interp, state);

	/* If the handler deleted its interpreter, this may close the connection,
	 * which libpq is still using: wait until it is done. */
	if (Tcl_InterpDeleted(interp))
		Tcl_DoWhenIdle(release_interp, (ClientData) interp);
	else
		Tcl_Release((ClientData) interp);
}

/**********************************
 * pg_notice_handler
 * Get or set the command to call with each notice or warning from the server.
 *
 * syntax:
 *	pg_notice_handler connection ?command?
 *
 * The text of the message is appended to the command.  An empty command means
 * to ignore the messages.  The command must not use the connection, which is
 * busy at this point.
 *
 * the return result is the command used up to now.  The default one prints
 * the messages to stderr.
 **********************************/
int
Pg_notice_handler(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, objc == 2 ? 2 : 3,
								"connection ?command?", &connid);

	if (conn == NULL)
		return TCL_ERROR;

	/* libpq does the same as this command, until given something else */
	if (connid->noticeInterp == NULL)
		Tcl_SetResult(interp, "puts -nonewline stderr", TCL_STATIC);
	else if (connid->noticeCommand != NULL)
		Tcl_SetObjResult(interp, connid->noticeCommand);

	if (objc == 3)
	{
		if (connid->noticeInterp == NULL)
			PQsetNoticeProcessor(conn, PgNoticeProcessor, (void *) connid);

		PgSetNoticeHandler(connid, interp, *Tcl_GetString(objv[2]) != '\0' ? objv[2] : NULL);
	}
	return TCL_OK;
}

/**********************************
 * The commands for large objects with 64-bit offsets.  Contrary to those
 * without the suffix, failures are Tcl errors.
 *
 * syntax:
 *	pg_lo_lseek64 conn fd offset whence
 *	pg_lo_tell64 conn fd
 *	pg_lo_truncate64 conn fd len
 *
 * whence is SEEK_SET, SEEK_CUR or SEEK_END.  The first two commands return the
 * position in the object, the last one returns zero.
 **********************************/
#ifdef PG_DIAG_SCHEMA_NAME		/* both are new to PostgreSQL 9.3 */
static int
set_lo_result(Tcl_Interp *interp, Pg_ConnectionId *connid, pg_int64 result)
{
	if (result < 0)
	{
		report_connection_error(interp, connid->conn);
		PgCheckConnectionState(connid);
		return TCL_ERROR;
	}
	Tcl_SetObjResult(interp, Tcl_NewWideIntObj(result));
	return TCL_OK;
}

int
Pg_lo_lseek64(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	static const char *whences[] = {"SEEK_SET", "SEEK_CUR", "SEEK_END", NULL};
	static const int whenceValues[] = {SEEK_SET, SEEK_CUR, SEEK_END};
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, 5, "conn fd offset whence", &connid);
	Tcl_WideInt offset;
	int			fd;
	int			whence;

	if (conn == NULL
		|| Tcl_GetIntFromObj(interp, objv[2], &fd) != TCL_OK
		|| Tcl_GetWideIntFromObj(interp, objv[3], &offset) != TCL_OK
		|| Tcl_GetIndexFromObj(interp, objv[4], whences, "whence", TCL_EXACT, &whence) != TCL_OK)
		return TCL_ERROR;

	return set_lo_result(interp, connid, lo_lseek64(conn, fd, offset, whenceValues[whence]));
}

int
Pg_lo_tell64(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, 3, "conn fd", &connid);
	int			fd;

	if (conn == NULL || Tcl_GetIntFromObj(interp, objv[2], &fd) != TCL_OK)
		return TCL_ERROR;

	return set_lo_result(interp, connid, lo_tell64(conn, fd));
}

int
Pg_lo_truncate64(ClientData cData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
	Pg_ConnectionId *connid;
	PGconn	   *conn = get_conn(interp, objc, objv, 4, "conn fd len", &connid);
	Tcl_WideInt length;
	int			fd;

	if (conn == NULL
		|| Tcl_GetIntFromObj(interp, objv[2], &fd) != TCL_OK
		|| Tcl_GetWideIntFromObj(interp, objv[3], &length) != TCL_OK)
		return TCL_ERROR;

	return set_lo_result(interp, connid, lo_truncate64(conn, fd, length));
}
#endif
