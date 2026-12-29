/* Copyright 2014 CyberTech Labs Ltd.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License. */

#include "scriptThread.h"

#include "scriptEngineWorker.h"

#include <QtCore/QEventLoop>
#include <QtCore/QDateTime>
#include <QtCore/QRandomGenerator>
#include <QtCore/QTimer>
#ifndef TRIK_NOQSCRIPT
#	include <QScriptValueIterator>
using ScriptValueIterator = QScriptValueIterator;
#else
#	include <QJSValueIterator>
using ScriptValueIterator = QJSValueIterator;
#endif
#include <QJsonObject>

#include "threading.h"
#include <QsLog.h>

using namespace trikScriptRunner;

ScriptThread::ScriptThread(Threading &threading, QString id, ScriptEngine *engine, QString script)
	: mId(std::move(id))
	, mEngine(engine)
	, mScript(std::move(script))
	, mThreading(threading)
{
}

ScriptThread::~ScriptThread() = default;

void ScriptThread::run()
{
	mThreading.releaseThreadInitializationSemaphore();
	QLOG_INFO() << "Started thread" << this;

	qsrand(QDateTime::currentMSecsSinceEpoch());

	// Pre-setup event loop for event-driven mode so the stopRunning signal
	// is captured even if emitted during evaluate() (before we'd normally
	// create the loop). The connection is DirectConnection since we're on
	// the managed thread; quit() is thread-safe if called from another thread.
	QEventLoop loop;
	connect(this, &ScriptThread::stopRunning, &loop, &QEventLoop::quit, Qt::DirectConnection);

#ifndef TRIK_NOQSCRIPT
	// If killThread() → abort() was called before run() entered evaluation,
	// mAborted is set but isEvaluating() was false, so abortEvaluation()
	// was never called on the engine. Check preemptively so the engine
	// starts in the aborted state and the infinite loop terminates.
	// Enable periodic event processing during evaluate() so queued
	// abortEvaluation() invocations (posted via QueuedConnection from
	// abort()) are delivered to this thread. Direct cross-thread calls
	// would race on engine internals (timeoutChecker, currentFrame)
	// which have no mutex protection in QScriptEngine.
	mEngine->setProcessEventsInterval(30);

	if (mAborted.loadRelaxed()) {
		mEngine->abortEvaluation(); // Same thread — safe
	}

	mEngine->evaluate(mScript);

	mEngine->setProcessEventsInterval(0); // Reset for event-driven mode

	if (mEngine->hasUncaughtException()) {
		if (!mAborted.loadRelaxed()) {
			const auto line = mEngine->uncaughtExceptionLineNumber();
			const auto &message = mEngine->uncaughtException().toString();
			const auto &backtrace = mEngine->uncaughtExceptionBacktrace();
			mError = tr("Line %1: %2").arg(QString::number(line), message);
			if (!backtrace.isEmpty()) {
				mError += "\n" + backtrace.join('\n');
			}
			QLOG_ERROR() << "[ScriptRunner] Script error:" << message << "at line" << line;
		}
	}
#else
	if (mAborted.loadRelaxed()) {
		mError = tr("Script aborted before evaluation");
		QLOG_INFO() << "[ScriptRunner] Script aborted before evaluation";
	}

	// Set thread-local engine reference so builtin functions (print, etc.)
	// can find the engine via currentEngineForThread(). The engine was created
	// on the worker thread where sEngineForThread was set, but after
	// moveToThread(this) the new thread's thread-local is still null.
	ScriptEngineWorker::sEngineForThread = mEngine.data();

	{
		const auto result = mEngine->evaluate(mScript);
		if (result.isError()) {
			if (!mAborted.loadRelaxed()) {
				mError = result.toString();
				QLOG_ERROR() << "[ScriptRunner] Script error:" << mError;
			}
		}
	}

	ScriptEngineWorker::sEngineForThread = nullptr;
#endif

	if (mError.isEmpty() && mThreading.inEventDrivenMode()) {
		// Poll inEventDrivenMode so the loop exits promptly when stopScript()
		// → reset() sets mInEventDrivenMode=false, even if the stopRunning
		// signal-to-signal chain is not delivered across threads.
		QTimer pollTimer;
		pollTimer.setInterval(50);
		pollTimer.setSingleShot(true);
		QObject::connect(&pollTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
		while (mThreading.inEventDrivenMode()) {
			pollTimer.start();
			loop.exec();
		}
	}

	mEvaluationFinished.storeRelaxed(1);
	// Clean up timers on this thread before exiting. The worker's reset()
	// runs on a different thread and would produce cross-thread Qt warnings
	// if it tried to stop or delete timers from there.
	mThreading.cleanupTimers();
	QLOG_INFO() << "Ended evaluation, thread" << this;
}

void ScriptThread::abort()
{
	// testAndSetRelaxed ensures only the first call runs the abort logic.
	// Subsequent calls (e.g. from reset() after terminate() in joinThread)
	// are no-ops, preventing SEGV from emitting stopRunning to a destroyed
	// stack-local QEventLoop (DirectConnection).
	if (!mAborted.testAndSetRelaxed(0, 1)) {
		return;
	}

	if (mEvaluationFinished.loadRelaxed()) {
		// Demoted to DEBUG — fires on every normal abort/restart cycle.
		QLOG_DEBUG() << "ScriptThread::abort() called but evaluation already finished for thread" << mId;
#ifndef TRIK_NOQSCRIPT
	} else {
		// Queue abortEvaluation() to run on this thread's event loop via
		// processEvents during evaluate(). Use mEngine as target: it was
		// moved to this ScriptThread (engine->moveToThread(thread)), so
		// the queued event lands on this thread's event queue where
		// QScriptEngine's processEventsInterval → processEvents can
		// process it. Posting to 'this' (ScriptThread) would route the
		// event to the creator thread's event loop instead.
		QMetaObject::invokeMethod(mEngine.data(), [this]() {
			if (mEngine->isEvaluating()) {
				mEngine->abortEvaluation();
			}
		}, Qt::QueuedConnection);
	}
#else
	} else {
		// QJSEngine: setInterrupted(true) causes the next JS bytecode instruction
		// to abort evaluation. This works for tight loops (each iteration checks
		// the interrupt flag at the op_loop back-edge).
		if (mEngine) {
			mEngine->setInterrupted(true);
		}

		// If setInterrupted doesn't stop evaluation (e.g. stuck in C++ code),
		// request thread termination as a last resort.
		QTimer::singleShot(2000, this, [this]() {
			if (mEvaluationFinished.loadRelaxed()) {
				return;
			}
			QLOG_WARN() << "ScriptThread abort: engine not stopped after 2s, terminating thread";
			QThread::msleep(100);  // give one more chance
			if (!mEvaluationFinished.loadRelaxed()) {
				requestInterruption();
			}
		});
	}
#endif

	Q_EMIT stopRunning();
}

QString ScriptThread::id() const
{
	return mId;
}

QString ScriptThread::error() const
{
	return mError;
}

bool ScriptThread::isEvaluating() const
{
#ifndef TRIK_NOQSCRIPT
	return mEngine && mEngine->isEvaluating();
#else
	return mEngine && !mEvaluationFinished.loadRelaxed();
#endif
}

void ScriptThread::onGetVariables(const QString &propertyName)
{
	if (mEngine != nullptr) {
		ScriptValueIterator it(mEngine->globalObject().property(propertyName));
		QJsonObject json;
		while (it.hasNext()) {
			it.next();
			json[it.name()] = it.value().toString();
		}
		Q_EMIT variablesReady(json);
	}
}
