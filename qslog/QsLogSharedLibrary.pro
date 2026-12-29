#force as a shared library
DEFINES += QSLOG_IS_SHARED_LIBRARY

include(qslog/QsLogSharedLibrary.pro)

# Override OBJECTS_DIR/MOC_DIR from submodule (points to source tree) to build dir
OBJECTS_DIR = $$OUT_PWD/qslog/build-QsLogShared/obj
MOC_DIR = $$OUT_PWD/qslog/build-QsLogShared/moc

#override target for backward compatibility
TARGET = trikRuntimeQsLog
#do not add a version major number to a name of dll
CONFIG += skip_target_version_ext
include(../global.pri)

# Override output dir so consuming targets find the library via -L$$GLOBAL_DESTDIR
DESTDIR = $$GLOBAL_DESTDIR
