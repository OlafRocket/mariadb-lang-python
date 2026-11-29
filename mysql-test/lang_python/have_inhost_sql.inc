# Skips the test unless the plugin is built with the experimental module
# inhost.sql (CMake option LANG_PYTHON_INHOST_SQL).  The system variable
# lang_python_db_access exists only in such a build.
if (`SELECT COUNT(*) = 0 FROM information_schema.SYSTEM_VARIABLES WHERE VARIABLE_NAME = 'LANG_PYTHON_DB_ACCESS'`)
{
  --skip Needs a plugin built with LANG_PYTHON_INHOST_SQL=ON
}
