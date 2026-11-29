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

#ifndef LANG_PYTHON_PY_INHOST_SERVICES_H
#define LANG_PYTHON_PY_INHOST_SERVICES_H

/*
  Members of the built-in `inhost` Python module other than inhost.sql:
  check_killed(), Killed, warn(), session.  See py_inhost_services.cc.
*/

#include <Python.h>

/* Methods of the module inhost: check_killed, warn */
extern PyMethodDef py_inhost_methods[];

/*
  Adds inhost.Killed and inhost.session to the module.  GIL held.
  Returns false on success, true on failure with a Python exception set.
*/
bool py_inhost_services_add(PyObject *inhost);

#endif /* LANG_PYTHON_PY_INHOST_SERVICES_H */
