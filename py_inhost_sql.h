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

#ifndef LANG_PYTHON_PY_INHOST_SQL_H
#define LANG_PYTHON_PY_INHOST_SQL_H

/*
  inhost.sql: the optional part of the built-in `inhost` Python module.

  Experimental.  The CMake option LANG_PYTHON_INHOST_SQL (default OFF)
  selects one of two implementations of this interface:

    ON    py_inhost_sql.cc       the submodule inhost.sql and the system
                                 variable lang_python_db_access
    OFF   py_inhost_sql_none.cc  neither exists

  The rest of the plugin uses only the two functions below.
*/

typedef struct _object PyObject;          /* Python.h (CPython) */
struct st_mysql_sys_var;                  /* mysql/plugin.h */

/*
  Adds the submodule `sql` to the module `inhost`.  GIL held.  Returns
  false on success, true on failure with a Python exception set.
  Without inhost.sql: adds nothing and returns false.
*/
bool py_inhost_sql_add(PyObject *inhost);

/* lang_python_db_access; nullptr without inhost.sql */
st_mysql_sys_var *py_inhost_sql_sys_var();

#endif /* LANG_PYTHON_PY_INHOST_SQL_H */
