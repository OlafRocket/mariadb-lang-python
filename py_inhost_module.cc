/*
   Copyright (c) 2026, Olaf Razzoli

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

/*
  Built-in `inhost` Python module (Phase 1.6).

  `inhost` is the namespace through which Python bodies reach the hosting
  server's services.  It deliberately does NOT mimic a client library:
  there is nothing to connect to; the code already runs inside mariadbd.
  Members:

      inhost.version         server version string
      inhost.check_killed()  raises inhost.Killed when the calling
                             statement was killed or has timed out
      inhost.Killed          the exception of check_killed()
      inhost.warn(msg)       adds an SQL warning to the calling statement
      inhost.session         the calling session: connection_id,
                             tx_isolation, tx_read_only
      inhost.sql             in-process database access; experimental and
                             present only in a build with the CMake option
                             LANG_PYTHON_INHOST_SQL (py_inhost_sql.h)

  Server interface: the members of this file use the plugin services and
  the functions of mysql/plugin.h only, with the session as an opaque
  handle.  They act on the session of the calling thread and raise
  RuntimeError on a thread that Python has started, which has none.
*/

#include <Python.h>

#include <my_global.h>
#include <my_pthread.h>                   /* _current_thd */
#include <my_sys.h>                       /* ME_WARNING */
#include <mysql/plugin.h>
#include <mysqld_error.h>
#include <mysql_version.h>

#include "py_inhost_module.h"
#include "py_inhost_sql.h"


static PyObject *KilledError;             /* inhost.Killed */


/*
  Session of the calling thread; nullptr with RuntimeError set when the
  thread has none.
*/
static MYSQL_THD calling_thd()
{
  MYSQL_THD thd= _current_thd();
  if (!thd)
    PyErr_SetString(PyExc_RuntimeError,
                    "inhost: this thread does not run a statement of the "
                    "server");
  return thd;
}


/* -------------------------------------------------------------------------
   inhost.check_killed(), inhost.warn()
   ------------------------------------------------------------------------- */

static PyObject *inhost_check_killed(PyObject *, PyObject *)
{
  MYSQL_THD thd= calling_thd();
  if (!thd)
    return nullptr;
  if (thd_kill_level(thd) == THD_IS_NOT_KILLED)
    Py_RETURN_NONE;
  PyErr_SetString(KilledError, "the statement was killed");
  return nullptr;
}

static PyObject *inhost_warn(PyObject *, PyObject *args)
{
  const char *msg;
  if (!PyArg_ParseTuple(args, "s", &msg))
    return nullptr;
  if (!calling_thd())
    return nullptr;
  my_printf_error(ER_UNKNOWN_ERROR, "%s", MYF(ME_WARNING), msg);
  Py_RETURN_NONE;
}

static PyMethodDef inhost_methods[]=
{
  { "check_killed", inhost_check_killed, METH_NOARGS,
    "check_killed() -> None\n\n"
    "Raise inhost.Killed when the calling statement was killed (KILL)\n"
    "or has exceeded max_statement_time; return None otherwise.\n"
    "For the loops of a long body: the server cannot interrupt Python\n"
    "code, the body has to ask." },
  { "warn", inhost_warn, METH_VARARGS,
    "warn(msg) -> None\n\n"
    "Add an SQL warning to the calling statement (SHOW WARNINGS).\n"
    "The server keeps max_error_count messages for a statement and\n"
    "turns a warning into an error where the statement does so for\n"
    "its own warnings (INSERT and UPDATE in a strict sql_mode)." },
  { nullptr, nullptr, 0, nullptr }
};


/* -------------------------------------------------------------------------
   inhost.session: one object; every attribute reads the session of the
   calling thread at the time of the access.
   ------------------------------------------------------------------------- */

static PyObject *session_connection_id(PyObject *, void *)
{
  MYSQL_THD thd= calling_thd();
  return thd ? PyLong_FromUnsignedLong(thd_get_thread_id(thd)) : nullptr;
}

static PyObject *session_tx_isolation(PyObject *, void *)
{
  /* Values of enum_tx_isolation, named as in @@tx_isolation */
  static const char *const names[]=
  { "READ-UNCOMMITTED", "READ-COMMITTED", "REPEATABLE-READ", "SERIALIZABLE" };

  MYSQL_THD thd= calling_thd();
  if (!thd)
    return nullptr;
  int level= thd_tx_isolation(thd);
  if (level < 0 || level >= (int) (sizeof(names) / sizeof(names[0])))
  {
    PyErr_Format(PyExc_RuntimeError, "unknown isolation level %d", level);
    return nullptr;
  }
  return PyUnicode_FromString(names[level]);
}

static PyObject *session_tx_read_only(PyObject *, void *)
{
  MYSQL_THD thd= calling_thd();
  return thd ? PyBool_FromLong(thd_tx_is_read_only(thd)) : nullptr;
}

static PyGetSetDef session_getset[]=
{
  { "connection_id", session_connection_id, nullptr,
    "Connection id of the calling session, as CONNECTION_ID()", nullptr },
  { "tx_isolation", session_tx_isolation, nullptr,
    "Isolation level of the current transaction, named as in "
    "@@tx_isolation", nullptr },
  { "tx_read_only", session_tx_read_only, nullptr,
    "True when the current transaction is read only", nullptr },
  { nullptr, nullptr, nullptr, nullptr, nullptr }
};

static PyType_Slot session_slots[]=
{
  { Py_tp_getset, session_getset },
  { Py_tp_doc, (void *) "The session that runs the calling statement "
                        "(read only)." },
  { 0, nullptr }
};

static PyType_Spec session_spec=
{
  "inhost.Session",
  sizeof(PyObject),
  0,
  Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION,
  session_slots
};

/* The object inhost.session; new reference */
static PyObject *make_session()
{
  PyObject *type= PyType_FromSpec(&session_spec);
  if (!type)
    return nullptr;
  PyObject *session= ((PyTypeObject *) type)->tp_alloc((PyTypeObject *) type,
                                                       0);
  Py_DECREF(type);                        /* the object keeps its type */
  return session;
}


/* -------------------------------------------------------------------------
   Module definition
   ------------------------------------------------------------------------- */

static struct PyModuleDef inhost_moduledef=
{
  PyModuleDef_HEAD_INIT,
  "inhost",
  "Services of the hosting MariaDB server (lang_python).\n\n"
  "Not a client library: the code already runs inside the server.\n"
  "Members: version (server version string); check_killed() and\n"
  "Killed; warn(msg); session (connection_id, tx_isolation,\n"
  "tx_read_only); sql (database access, experimental, present only\n"
  "when built in).",
  -1,
  inhost_methods,
  nullptr, nullptr, nullptr, nullptr
};

extern "C" PyObject *PyInit_lang_python_inhost(void)
{
  PyObject *inhost= PyModule_Create(&inhost_moduledef);
  if (!inhost)
    return nullptr;

  /*
    Killed derives from BaseException, as KeyboardInterrupt does: an
    `except Exception` in the body does not catch it, so the kill ends
    the body.
  */
  KilledError= PyErr_NewExceptionWithDoc(
    "inhost.Killed",
    "The calling statement was killed or has timed out "
    "(raised by inhost.check_killed()).",
    PyExc_BaseException, nullptr);

  if (!KilledError ||
      PyModule_AddObjectRef(inhost, "Killed", KilledError) < 0 ||
      PyModule_AddStringConstant(inhost, "version", MYSQL_SERVER_VERSION) < 0 ||
      PyModule_Add(inhost, "session", make_session()) < 0 ||
      py_inhost_sql_add(inhost))
  {
    Py_DECREF(inhost);
    return nullptr;
  }
  return inhost;
}
