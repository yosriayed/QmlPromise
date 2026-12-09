#include <QCoreApplication>
#include <QTest>
#include <QJSEngine>
#include <QQmlEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QtConcurrent/QtConcurrent>
#include <memory>
#include "QmlPromise/QmlPromise"

struct NonDefaultResult
{
    explicit NonDefaultResult(int value) : value(value) {}
    int value;
};
Q_DECLARE_METATYPE(NonDefaultResult)

class TestQmlPromise : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE QJSValue fetchAsyncGreeting(QJSEngine *engine = nullptr)
    {
        QFuture<QString> future = QtConcurrent::run([]() {
            QThread::msleep(20);
            return QString("QmlSuccess");
        });
        return QmlPromise::fromFuture(this, future, engine);
    }

    Q_INVOKABLE QJSValue fetchMappedAsync(int input)
    {
        QFuture<NonDefaultResult> future = QtConcurrent::run([input]() {
            QThread::msleep(15);
            return NonDefaultResult(input);
        });
        return QmlPromise::tryFromFuture(this, future, [](const NonDefaultResult &r) {
            return QVariantMap{
                { QStringLiteral("doubled"), r.value * 2 }
            };
        });
    }

    Q_INVOKABLE QJSValue immediateResolved(int value)
    {
        return QmlPromise::resolved(this, value);
    }

    Q_INVOKABLE QJSValue immediateResolvedZero()
    {
        return QmlPromise::resolved(this, 0);
    }

    Q_INVOKABLE QJSValue immediateResolvedVoid()
    {
        return QmlPromise::resolved(this);
    }

    Q_INVOKABLE QJSValue immediateResolvedNullptrEngine()
    {
        return QmlPromise::resolved(this, nullptr);
    }

    Q_INVOKABLE QJSValue immediateRejected(const QString &reason)
    {
        return QmlPromise::rejected(this, reason);
    }

private:
    template <typename T>
    void verifyIndependentObservers(int outcome)
    {
        QJSEngine engine;
        QObject context;
        QPromise<T> producer;
        producer.start();
        auto future = producer.future();
        auto continuation = future.then([](QFuture<T>) { return 123; });
        engine.globalObject().setProperty("p1", QmlPromise::fromFuture(&context, future, &engine));
        engine.globalObject().setProperty("p2", QmlPromise::fromPromise(&context, producer, &engine));
        QVERIFY(!engine.evaluate(
            "var first = 'pending', second = 'pending';"
            "p1.then(v => first = 'resolved', e => first = String(e));"
            "p2.then(v => second = 'resolved', e => second = String(e));"
        ).isError());

        if (outcome == 1) {
            producer.setException(std::make_exception_ptr(std::runtime_error("expected failure")));
        } else if (outcome == 2) {
            future.cancel();
        } else if (outcome == 3) {
            producer.setException(std::make_exception_ptr(42));
        } else if constexpr (!std::is_void_v<T>) {
            producer.addResult(42);
        }
        producer.finish();

        const QString expected = outcome == 0 ? QStringLiteral("resolved")
            : outcome == 1 ? QStringLiteral("expected failure")
            : outcome == 2 ? QStringLiteral("Operation was canceled.")
            : QStringLiteral("An unknown error occurred in the background task.");
        QTRY_COMPARE(engine.globalObject().property("first").toString(), expected);
        QTRY_COMPARE(engine.globalObject().property("second").toString(), expected);
        if (outcome == 0) {
            QTRY_VERIFY(continuation.isFinished());
            QCOMPARE(continuation.result(), 123);
        }
    }

    template <typename T>
    void verifyEngineDestruction()
    {
        QObject context;
        QPromise<T> producer;
        producer.start();
        auto *engine = new QJSEngine;
        auto promise = QmlPromise::fromPromise(&context, producer, engine);
        QVERIFY(promise.isObject());
        delete engine;
        if constexpr (!std::is_void_v<T>) {
            producer.addResult(QStringLiteral("completed after engine destruction"));
        }
        producer.finish();
        QCoreApplication::processEvents();
    }

private slots:
    void testConversionWithoutFinallyPolyfill()
    {
        QJSEngine engine;
        QObject context;
        engine.evaluate("delete Promise.prototype.finally");
        engine.globalObject().setProperty("p1",
            QmlPromise::fromFuture(&context, QtFuture::makeReadyValueFuture(10), &engine));
        engine.globalObject().setProperty("p2",
            QmlPromise::fromFuture(&context, QtFuture::makeReadyValueFuture(20), &engine));
        QPromise<int> producer;
        producer.start();
        engine.globalObject().setProperty("failed", QmlPromise::fromPromise(&context, producer, &engine));
        QVERIFY(!engine.evaluate(
            "var sum = 0; var error = '';"
            "Promise.all([p1, p2]).then(values => sum = values[0] + values[1]);"
            "failed.catch(reason => error = String(reason));"
        ).isError());
        producer.setException(std::make_exception_ptr(std::runtime_error("expected failure")));
        producer.finish();
        QTRY_COMPARE(engine.globalObject().property("sum").toInt(), 30);
        QTRY_COMPARE(engine.globalObject().property("error").toString(), QStringLiteral("expected failure"));
        QCOMPARE(engine.evaluate("typeof Promise.prototype.finally").toString(), QStringLiteral("undefined"));
    }

    void testCachedFactorySurvivesGarbageCollection()
    {
        QJSEngine engine;
        QObject context;
        QVERIFY(!engine.evaluate("var values = []; var failures = 0;").isError());
        for (int i = 0; i < 16; ++i) {
            QPromise<int> producer;
            producer.start();
            engine.globalObject().setProperty("promise", QmlPromise::fromPromise(&context, producer, &engine));
            QVERIFY(!engine.evaluate("promise.then(v => values.push(v), () => ++failures);").isError());
            engine.collectGarbage();
            producer.addResult(i);
            producer.finish();
            QTRY_COMPARE(engine.evaluate("values.length").toInt(), i + 1);
            QCOMPARE(engine.evaluate("values[values.length - 1]").toInt(), i);
            engine.globalObject().deleteProperty("promise");
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            engine.collectGarbage();
        }
        QCOMPARE(engine.evaluate("failures").toInt(), 0);
    }

    void testCacheIsLocalToEachEngine()
    {
        QObject context;
        // Recreate engines after destruction as well as using two simultaneously.
        for (int round = 0; round < 3; ++round) {
            QJSEngine first;
            QJSEngine second;
            first.evaluate("Promise.prototype.engineTag = 'first'; var result = 0;");
            second.evaluate("Promise.prototype.engineTag = 'second'; var result = 0;");
            QPromise<int> producer;
            producer.start();
            auto p1 = QmlPromise::fromPromise(&context, producer, &first);
            auto p2 = QmlPromise::fromPromise(&context, producer, &second);
            QCOMPARE(p1.property("engineTag").toString(), QStringLiteral("first"));
            QCOMPARE(p2.property("engineTag").toString(), QStringLiteral("second"));
            first.globalObject().setProperty("promise", p1);
            second.globalObject().setProperty("promise", p2);
            QVERIFY(!first.evaluate("promise.then(v => result = v);").isError());
            QVERIFY(!second.evaluate("promise.then(v => result = v);").isError());
            producer.addResult(round + 1);
            producer.finish();
            QTRY_COMPARE(first.globalObject().property("result").toInt(), round + 1);
            QTRY_COMPARE(second.globalObject().property("result").toInt(), round + 1);
        }
    }

    void testExplicitPolyfillRepairWithCachedFactory()
    {
        QJSEngine engine;
        QObject context;
        QmlPromise::fromFuture(&context, QtFuture::makeReadyValueFuture(1), &engine);
        QmlPromise::installFinallyPolyfill(&engine);
        QVERIFY(engine.evaluate("delete Promise.prototype.finally").toBool());
        engine.globalObject().setProperty("promise",
            QmlPromise::fromFuture(&context, QtFuture::makeReadyValueFuture(42), &engine));
        QCOMPARE(engine.evaluate("typeof Promise.prototype.finally").toString(), QStringLiteral("undefined"));
        QmlPromise::installFinallyPolyfill(&engine);
        QVERIFY(!engine.evaluate(
            "var result = 0; var cleanedUp = false;"
            "promise.then(v => result = v).finally(() => cleanedUp = true);"
        ).isError());
        QTRY_VERIFY(engine.globalObject().property("cleanedUp").toBool());
        QCOMPARE(engine.globalObject().property("result").toInt(), 42);
    }

    void testIndependentObservers_data()
    {
        QTest::addColumn<int>("outcome");
        QTest::newRow("success") << 0;
        QTest::newRow("exception") << 1;
        QTest::newRow("cancellation") << 2;
        QTest::newRow("unknown exception") << 3;
    }

    void testIndependentObservers()
    {
        QFETCH(int, outcome);
        verifyIndependentObservers<int>(outcome);
        verifyIndependentObservers<void>(outcome);
    }

    void testEngineDestruction()
    {
        verifyEngineDestruction<QString>();
        verifyEngineDestruction<void>();
    }

    void testContextDestruction()
    {
        QJSEngine engine;
        auto *context = new QObject;
        QPromise<int> producer;
        producer.start();
        engine.globalObject().setProperty("promise", QmlPromise::fromPromise(context, producer, &engine));
        engine.evaluate("var settled = false; promise.then(() => settled = true, () => settled = true);");
        delete context;
        producer.addResult(42);
        producer.finish();
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!engine.globalObject().property("settled").toBool());
        QVERIFY(engine.findChildren<QFutureWatcherBase *>().isEmpty());
    }

    void testNonDefaultConstructibleResult()
    {
        QJSEngine engine;
        QObject context;
        QPromise<NonDefaultResult> producer;
        producer.start();
        // Finish before observing to cover already-completed futures as well.
        producer.addResult(NonDefaultResult(73));
        producer.finish();
        engine.globalObject().setProperty("promise", QmlPromise::fromPromise(&context, producer, &engine));
        engine.evaluate("var done = false; var result; promise.then(v => { result = v; done = true; });");
        QTRY_VERIFY(engine.globalObject().property("done").toBool());
        const QVariant result = engine.globalObject().property("result").toVariant();
        QCOMPARE(result.metaType(), QMetaType::fromType<NonDefaultResult>());
        QCOMPARE(static_cast<const NonDefaultResult *>(result.constData())->value, 73);
    }

    void initTestCase() {}

    void testValuePromiseResolution()
    {
        QJSEngine engine;
        QObject context;

        QFuture<QString> future = QtConcurrent::run([]() {
            QThread::msleep(50);
            return QString("SuccessResult");
        });

        QJSValue promise = QmlPromise::fromFuture(&context, future, &engine);
        QVERIFY(!promise.isError());
        QVERIFY(promise.isObject());

        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("resolvedValue", "");
        engine.globalObject().setProperty("isDone", false);

        engine.evaluate(
            "myPromise.then(function(val) {"
            "    resolvedValue = val;"
            "    isDone = true;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("isDone").toBool() == true, 5000);
        QCOMPARE(engine.globalObject().property("resolvedValue").toString(), QString("SuccessResult"));
    }

    void testVoidPromiseResolution()
    {
        QJSEngine engine;
        QObject context;

        QFuture<void> future = QtConcurrent::run([]() {
            QThread::msleep(50);
        });

        QJSValue promise = QmlPromise::toPromise(&context, future, &engine);
        QVERIFY(!promise.isError());

        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("isVoidDone", false);

        engine.evaluate(
            "myPromise.then(function() {"
            "    isVoidDone = true;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("isVoidDone").toBool() == true, 5000);
    }

    void testPromiseRejectionOnException()
    {
        QJSEngine engine;
        QObject context;

        QFuture<QString> future = QtConcurrent::run([]() -> QString {
            QThread::msleep(50);
            throw std::runtime_error("Simulated Failure Message");
        });

        QJSValue promise = QmlPromise::fromFuture(&context, future, &engine);

        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("caughtError", "");
        engine.globalObject().setProperty("didFail", false);

        engine.evaluate(
            "myPromise.then(function(val) {"
            "    /* should not be called */"
            "}).catch(function(err) {"
            "    caughtError = String(err);"
            "    didFail = true;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("didFail").toBool() == true, 5000);
        const QString errStr = engine.globalObject().property("caughtError").toString();
        QVERIFY(!errStr.isEmpty());
        QVERIFY(errStr.contains("std::exception") ||
                errStr.contains("Simulated Failure Message") ||
                errStr.contains("Unknown exception"));
    }

    void testPromiseAllComposition()
    {
        QJSEngine engine;
        QObject context;

        QFuture<int> f1 = QtConcurrent::run([]() { return 10; });
        QFuture<int> f2 = QtConcurrent::run([]() { return 20; });

        QJSValue p1 = QmlPromise::fromFuture(&context, f1, &engine);
        QJSValue p2 = QmlPromise::fromFuture(&context, f2, &engine);

        engine.globalObject().setProperty("p1", p1);
        engine.globalObject().setProperty("p2", p2);
        engine.globalObject().setProperty("sumResult", 0);
        engine.globalObject().setProperty("allDone", false);

        engine.evaluate(
            "Promise.all([p1, p2]).then(function(values) {"
            "    sumResult = values[0] + values[1];"
            "    allDone = true;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("allDone").toBool() == true, 5000);
        QCOMPARE(engine.globalObject().property("sumResult").toInt(), 30);
    }

    void testFinallyPropertyDescriptor()
    {
        QJSEngine engine;
        engine.evaluate("delete Promise.prototype.finally");
        QmlPromise::installFinallyPolyfill(&engine);
        const auto check = engine.evaluate(R"js(
            (() => {
                const descriptor = Object.getOwnPropertyDescriptor(Promise.prototype, 'finally');
                const promise = Promise.resolve(42);
                for (const key in promise) {
                    if (key === 'finally') return false;
                }
                return !descriptor.enumerable && descriptor.writable && descriptor.configurable;
            })()
        )js");
        QVERIFY2(!check.isError(), qPrintable(check.toString()));
        QVERIFY(check.toBool());
        const auto installed = engine.evaluate("Promise.prototype.finally");
        QmlPromise::installFinallyPolyfill(&engine);
        QVERIFY(installed.strictlyEquals(engine.evaluate("Promise.prototype.finally")));
    }

    void testFinallyIgnoresCustomResolve()
    {
        QJSEngine engine;
        engine.evaluate("delete Promise.prototype.finally");
        QmlPromise::installFinallyPolyfill(&engine);
        const auto setup = engine.evaluate(R"js(
            var outcome = 'pending';
            function CustomPromise(executor) { return new Promise(executor); }
            CustomPromise.resolve = function() { throw 'custom resolve must not run'; };
            var promise = Promise.resolve(42);
            promise.constructor = CustomPromise;
            // Changing the public intrinsic after installation must not affect finally either.
            Promise.resolve = CustomPromise.resolve;
            promise.finally(() => undefined).then(
                value => outcome = String(value), reason => outcome = String(reason));
        )js");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QTRY_COMPARE(engine.globalObject().property("outcome").toString(), QStringLiteral("42"));
    }

    void testFinallySpecies()
    {
        QJSEngine engine;
        engine.evaluate("delete Promise.prototype.finally");
        QmlPromise::installFinallyPolyfill(&engine);
        const auto setup = engine.evaluate(R"js(
            var outcome = 'pending', constructions = 0;
            function Species(executor) { ++constructions; return new Promise(executor); }
            Species.resolve = function() { throw 'species resolve must not run'; };
            var constructor = {};
            constructor[Symbol.species] = Species;
            // A generic receiver isolates finally's species handling from Qt's native then.
            var receiver = { constructor: constructor, then: function(resolve) { return resolve(42); } };
            Promise.prototype.finally.call(receiver, () => ({ then: resolve => resolve('cleanup') }))
                .then(value => outcome = String(value), reason => outcome = String(reason));
        )js");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QTRY_COMPARE(engine.globalObject().property("outcome").toString(), QStringLiteral("42"));
        QCOMPARE(engine.globalObject().property("constructions").toInt(), 1);
        const auto invalid = engine.evaluate(R"js(
            (() => {
                constructor[Symbol.species] = () => {};
                try { Promise.prototype.finally.call(receiver, null); }
                catch (error) { return error instanceof TypeError; }
                return false;
            })()
        )js");
        QVERIFY2(!invalid.isError(), qPrintable(invalid.toString()));
        QVERIFY(invalid.toBool());
    }

    void testPromiseFinallyResolved()
    {
        QJSEngine engine;
        QmlPromise::installFinallyPolyfill(&engine);
        QObject context;

        QFuture<QString> future = QtConcurrent::run([]() {
            QThread::msleep(20);
            return QString("FinallySuccess");
        });

        QJSValue promise = QmlPromise::fromFuture(&context, future, &engine);
        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("finallyCalled", false);
        engine.globalObject().setProperty("passedThroughValue", "");

        engine.evaluate(
            "myPromise"
            ".finally(function() {"
            "    finallyCalled = true;"
            "})"
            ".then(function(val) {"
            "    passedThroughValue = val;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("finallyCalled").toBool() == true, 5000);
        QCOMPARE(engine.globalObject().property("passedThroughValue").toString(), QString("FinallySuccess"));
    }

    void testPromiseFinallyRejected()
    {
        QJSEngine engine;
        QmlPromise::installFinallyPolyfill(&engine);
        QObject context;

        QFuture<QString> future = QtConcurrent::run([]() -> QString {
            QThread::msleep(20);
            throw std::runtime_error("Simulated Failure For Finally");
        });

        QJSValue promise = QmlPromise::fromFuture(&context, future, &engine);
        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("finallyCalled", false);
        engine.globalObject().setProperty("caughtError", "");

        engine.evaluate(
            "myPromise"
            ".finally(function() {"
            "    finallyCalled = true;"
            "})"
            ".catch(function(err) {"
            "    caughtError = String(err);"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("finallyCalled").toBool() == true, 5000);
        const QString errStr = engine.globalObject().property("caughtError").toString();
        QVERIFY(!errStr.isEmpty());
        QVERIFY(errStr.contains("std::exception") ||
                errStr.contains("Simulated Failure For Finally") ||
                errStr.contains("Unknown exception"));
    }

    void testPromiseChainedThenCatchFinally()
    {
        QJSEngine engine;
        QmlPromise::installFinallyPolyfill(&engine);
        QObject context;

        QFuture<int> future = QtConcurrent::run([]() {
            QThread::msleep(20);
            return 42;
        });

        QJSValue promise = QmlPromise::fromFuture(&context, future, &engine);
        engine.globalObject().setProperty("myPromise", promise);
        engine.globalObject().setProperty("thenExecuted", false);
        engine.globalObject().setProperty("catchExecuted", false);
        engine.globalObject().setProperty("finallyExecuted", false);

        engine.evaluate(
            "myPromise"
            ".then(function(res) {"
            "    thenExecuted = (res === 42);"
            "})"
            ".catch(function(err) {"
            "    catchExecuted = true;"
            "})"
            ".finally(function() {"
            "    finallyExecuted = true;"
            "});"
        );

        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("finallyExecuted").toBool() == true, 5000);
        QVERIFY(engine.globalObject().property("thenExecuted").toBool());
        QVERIFY(!engine.globalObject().property("catchExecuted").toBool());
    }

    void testPromiseFinallyInQml()
    {
        QQmlEngine engine;
        QmlPromise::installFinallyPolyfill(&engine);
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), this);

        QQmlComponent component(&engine);
        component.setData(
            "import QtQml\n"
            "QtObject {\n"
            "    property bool finallyDone: false\n"
            "    property string result: ''\n"
            "    Component.onCompleted: {\n"
            "        backend.fetchAsyncGreeting()\n"
            "            .then(function(res) { result = res; })\n"
            "            .catch(function(err) {})\n"
            "            .finally(function() { finallyDone = true; });\n"
            "    }\n"
            "}\n",
            QUrl()
        );

        QVERIFY2(!component.isError(), qPrintable(component.errorString()));
        QScopedPointer<QObject> obj(component.create());
        QVERIFY2(!obj.isNull(), qPrintable(component.errorString()));
        QTRY_VERIFY_WITH_TIMEOUT(obj->property("finallyDone").toBool() == true, 5000);
        QCOMPARE(obj->property("result").toString(), QString("QmlSuccess"));
    }

    void testResolvedImmediate()
    {
        QJSEngine engine;
        QObject context;

        engine.globalObject().setProperty("pVoid", QmlPromise::resolved(&context, &engine));
        engine.globalObject().setProperty("pZero", QmlPromise::resolved(&context, 0, &engine));
        engine.globalObject().setProperty("pInt", QmlPromise::resolved(&context, 42, &engine));
        engine.globalObject().setProperty("pCstr", QmlPromise::resolved(&context, "hello literal", &engine));
        engine.globalObject().setProperty("pStr", QmlPromise::resolved(&context, QStringLiteral("qt string"), &engine));
        engine.globalObject().setProperty("pMap", QmlPromise::resolved(&context,
            QVariantMap{{ QStringLiteral("ok"), true }, { QStringLiteral("count"), 3 }}, &engine));
        engine.globalObject().setProperty("pDirectEngineVoid", QmlPromise::resolved(&engine));
        engine.globalObject().setProperty("pDirectEngineVal", QmlPromise::resolved(&engine, 99));

        const auto eval = engine.evaluate(R"js(
            var done = false;
            var out = {};
            Promise.all([pVoid, pZero, pInt, pCstr, pStr, pMap, pDirectEngineVoid, pDirectEngineVal])
                .then(function(vals) {
                    out.voidIsUndef = (vals[0] === undefined);
                    out.zero = vals[1];
                    out.zeroType = typeof vals[1];
                    out.num = vals[2];
                    out.cstr = vals[3];
                    out.str = vals[4];
                    out.mapOk = vals[5].ok;
                    out.mapCount = vals[5].count;
                    out.directVoid = (vals[6] === undefined);
                    out.directVal = vals[7];
                    done = true;
                });
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));
        QTRY_VERIFY(engine.globalObject().property("done").toBool());

        const QJSValue out = engine.globalObject().property("out");
        QVERIFY(out.property("voidIsUndef").toBool());
        QCOMPARE(out.property("zero").toInt(), 0);
        QCOMPARE(out.property("zeroType").toString(), QStringLiteral("number"));
        QCOMPARE(out.property("num").toInt(), 42);
        QCOMPARE(out.property("cstr").toString(), QStringLiteral("hello literal"));
        QCOMPARE(out.property("str").toString(), QStringLiteral("qt string"));
        QVERIFY(out.property("mapOk").toBool());
        QCOMPARE(out.property("mapCount").toInt(), 3);
        QVERIFY(out.property("directVoid").toBool());
        QCOMPARE(out.property("directVal").toInt(), 99);
    }

    void testRejectedImmediate()
    {
        QJSEngine engine;
        QmlPromise::installFinallyPolyfill(&engine);
        QObject context;

        engine.globalObject().setProperty("rStr",
            QmlPromise::rejected(&context, QStringLiteral("invalid state"), &engine));
        engine.globalObject().setProperty("rCstr",
            QmlPromise::rejected(&context, "c-string error", &engine));
        engine.globalObject().setProperty("rMap",
            QmlPromise::rejected(&context, QVariantMap{{ QStringLiteral("code"), 400 }}, &engine));
        engine.globalObject().setProperty("rErr",
            QmlPromise::rejected(&context,
                engine.newErrorObject(QJSValue::TypeError, QStringLiteral("bad arg")), &engine));
        engine.globalObject().setProperty("rDirect",
            QmlPromise::rejected(&engine, "direct engine"));

        const auto eval = engine.evaluate(R"js(
            var caught = {};
            var finallyRan = false;
            var count = 0;
            rStr.finally(() => { finallyRan = true; }).catch(e => { caught.str = e; ++count; });
            rCstr.catch(e => { caught.cstr = e; ++count; });
            rMap.catch(e => { caught.code = e.code; ++count; });
            rErr.catch(e => { caught.isTypeError = (e instanceof TypeError); caught.errMsg = e.message; ++count; });
            rDirect.catch(e => { caught.direct = e; ++count; });
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));
        QTRY_COMPARE(engine.globalObject().property("count").toInt(), 5);

        QVERIFY(engine.globalObject().property("finallyRan").toBool());
        const QJSValue caught = engine.globalObject().property("caught");
        QCOMPARE(caught.property("str").toString(), QStringLiteral("invalid state"));
        QCOMPARE(caught.property("cstr").toString(), QStringLiteral("c-string error"));
        QCOMPARE(caught.property("code").toInt(), 400);
        QVERIFY(caught.property("isTypeError").toBool());
        QCOMPARE(caught.property("errMsg").toString(), QStringLiteral("bad arg"));
        QCOMPARE(caught.property("direct").toString(), QStringLiteral("direct engine"));
    }

    void testTryVariantsSilentWithoutEngine()
    {
        QObject orphan;
        QPromise<int> producer;
        producer.start();
        producer.addResult(10);
        producer.finish();

        QPromise<void> voidProducer;
        voidProducer.start();
        voidProducer.finish();

        // Any unexpected qWarning fails this test.
        QTest::failOnWarning();

        QVERIFY(QmlPromise::tryResolved(&orphan).isUndefined());
        QVERIFY(QmlPromise::tryResolved(&orphan, 123).isUndefined());
        QVERIFY(QmlPromise::tryResolved(&orphan, nullptr).isUndefined());
        QVERIFY(QmlPromise::tryResolved(nullptr).isUndefined());
        QVERIFY(QmlPromise::tryResolved(nullptr, 123).isUndefined());
        QVERIFY(QmlPromise::tryRejected(&orphan, QStringLiteral("no engine")).isUndefined());
        QVERIFY(QmlPromise::tryRejected(nullptr, "no engine").isUndefined());
        QVERIFY(QmlPromise::tryFromFuture(&orphan, QtFuture::makeReadyValueFuture(7)).isUndefined());
        QVERIFY(QmlPromise::tryToPromise(&orphan, voidProducer.future()).isUndefined());
        QVERIFY(QmlPromise::tryFromPromise(&orphan, producer).isUndefined());
        QVERIFY(QmlPromise::tryToPromise(nullptr, producer).isUndefined());

        bool mapperCalled = false;
        QVERIFY(QmlPromise::tryFromFuture(&orphan, QtFuture::makeReadyValueFuture(7),
                                          [&](int v) { mapperCalled = true; return v; }).isUndefined());
        QVERIFY(QmlPromise::tryFromPromise(&orphan, producer,
                                           [&](int v) { mapperCalled = true; return v; }).isUndefined());
        QVERIFY(QmlPromise::tryToPromise(&orphan, voidProducer.future(),
                                         [&]() { mapperCalled = true; return 1; }).isUndefined());
        QVERIFY(!mapperCalled);

        // When an engine IS provided, try* behaves identically to the standard helpers.
        QJSEngine engine;
        engine.globalObject().setProperty("tRes", QmlPromise::tryResolved(&orphan, 11, &engine));
        engine.globalObject().setProperty("tRej", QmlPromise::tryRejected(&orphan, "nope", &engine));
        engine.globalObject().setProperty("tMap",
            QmlPromise::tryFromFuture(&orphan, QtFuture::makeReadyValueFuture(20),
                                      [](int v) { return v + 2; }, &engine));
        engine.globalObject().setProperty("tProm",
            QmlPromise::tryFromPromise(&orphan, producer, [](int v) { return v * 3; }, &engine));

        const auto eval = engine.evaluate(R"js(
            var ok = false;
            var values = [];
            var rejectedMsg = '';
            Promise.all([tRes, tMap, tProm]).then(v => { values = v; ok = true; });
            tRej.catch(e => { rejectedMsg = String(e); });
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));
        QTRY_VERIFY(engine.globalObject().property("ok").toBool());
        QTRY_COMPARE(engine.globalObject().property("rejectedMsg").toString(), QStringLiteral("nope"));
        QCOMPARE(engine.evaluate("values[0]").toInt(), 11);
        QCOMPARE(engine.evaluate("values[1]").toInt(), 22);
        QCOMPARE(engine.evaluate("values[2]").toInt(), 30);
    }

    void testStandardImmediateHelpersWarnWithoutEngine()
    {
        QObject orphan;
        QTest::ignoreMessage(QtWarningMsg, "QmlPromise::resolved: Unable to locate QJSEngine from context.");
        QVERIFY(QmlPromise::resolved(&orphan).isUndefined());

        QTest::ignoreMessage(QtWarningMsg, "QmlPromise::resolved: Unable to locate QJSEngine from context.");
        QVERIFY(QmlPromise::resolved(&orphan, 42).isUndefined());

        QTest::ignoreMessage(QtWarningMsg, "QmlPromise::rejected: Unable to locate QJSEngine from context.");
        QVERIFY(QmlPromise::rejected(&orphan, QStringLiteral("err")).isUndefined());

        QTest::ignoreMessage(QtWarningMsg, "QmlPromise::resolved: A context object is required.");
        QVERIFY(QmlPromise::resolved(nullptr).isUndefined());
    }

    void testMapperAsyncAndThreadAffinity()
    {
        QJSEngine engine;
        QObject context;
        QThread *workerThread = nullptr;
        QThread *mapperThread = nullptr;

        QFuture<NonDefaultResult> future = QtConcurrent::run([&workerThread]() {
            workerThread = QThread::currentThread();
            QThread::msleep(20);
            return NonDefaultResult(21);
        });

        QJSValue asyncMapped = QmlPromise::fromFuture(
            &context,
            future,
            [&mapperThread](const NonDefaultResult &r) {
                mapperThread = QThread::currentThread();
                return QVariantMap{
                    { QStringLiteral("value"), r.value * 2 },
                    { QStringLiteral("label"), QStringLiteral("mapped") }
                };
            },
            &engine);

        // Pointer-to-data-member mapper via fromPromise
        QPromise<NonDefaultResult> memberProducer;
        memberProducer.start();
        memberProducer.addResult(NonDefaultResult(77));
        memberProducer.finish();
        QJSValue memberMapped = QmlPromise::fromPromise(
            &context, memberProducer, &NonDefaultResult::value, &engine);

        // Fast-path already-finished future with mapper
        QJSValue readyMapped = QmlPromise::toPromise(
            &context, QtFuture::makeReadyValueFuture(11), [](int v) { return v + 1; }, &engine);

        // Move-only mapper on an async future
        QFuture<int> moveOnlyFuture = QtConcurrent::run([]() {
            QThread::msleep(10);
            return 30;
        });
        QJSValue moveOnlyMapped = QmlPromise::fromFuture(
            &context,
            moveOnlyFuture,
            [offset = std::make_unique<int>(5)](int v) { return v + *offset; },
            &engine);

        engine.globalObject().setProperty("pAsync", asyncMapped);
        engine.globalObject().setProperty("pMember", memberMapped);
        engine.globalObject().setProperty("pReady", readyMapped);
        engine.globalObject().setProperty("pMoveOnly", moveOnlyMapped);

        const auto eval = engine.evaluate(R"js(
            var done = false;
            var res = {};
            Promise.all([pAsync, pMember, pReady, pMoveOnly]).then(vals => {
                res.value = vals[0].value;
                res.label = vals[0].label;
                res.member = vals[1];
                res.ready = vals[2];
                res.moveOnly = vals[3];
                done = true;
            });
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));
        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("done").toBool(), 5000);

        QCOMPARE(mapperThread, engine.thread());
        QVERIFY(workerThread != nullptr);
        QVERIFY(workerThread != mapperThread);

        const QJSValue res = engine.globalObject().property("res");
        QCOMPARE(res.property("value").toInt(), 42);
        QCOMPARE(res.property("label").toString(), QStringLiteral("mapped"));
        QCOMPARE(res.property("member").toInt(), 77);
        QCOMPARE(res.property("ready").toInt(), 12);
        QCOMPARE(res.property("moveOnly").toInt(), 35);
    }

    void testMapperVoidCombinations()
    {
        QJSEngine engine;
        QObject context;

        // 1) QFuture<void> + 0-arg mapper returning a value
        QFuture<void> voidFuture1 = QtConcurrent::run([]() { QThread::msleep(15); });
        QJSValue p1 = QmlPromise::fromFuture(
            &context, voidFuture1, []() { return QStringLiteral("void-mapped"); }, &engine);

        // 2) QFuture<void> + 0-arg void-returning mapper
        bool sideEffectFromVoid = false;
        QFuture<void> voidFuture2 = QtConcurrent::run([]() { QThread::msleep(15); });
        QJSValue p2 = QmlPromise::fromFuture(
            &context, voidFuture2, [&sideEffectFromVoid]() { sideEffectFromVoid = true; }, &engine);

        // 3) QFuture<int> + void-returning mapper (e.g. mutating main-thread state)
        int capturedValue = 0;
        QFuture<int> intFuture = QtConcurrent::run([]() {
            QThread::msleep(15);
            return 123;
        });
        QJSValue p3 = QmlPromise::fromFuture(
            &context, intFuture, [&capturedValue](int v) { capturedValue = v; }, &engine);

        engine.globalObject().setProperty("p1", p1);
        engine.globalObject().setProperty("p2", p2);
        engine.globalObject().setProperty("p3", p3);

        const auto eval = engine.evaluate(R"js(
            var done = false;
            var out = {};
            Promise.all([p1, p2, p3]).then(vals => {
                out.v1 = vals[0];
                out.v2Undef = (vals[1] === undefined);
                out.v3Undef = (vals[2] === undefined);
                done = true;
            });
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));
        QTRY_VERIFY_WITH_TIMEOUT(engine.globalObject().property("done").toBool(), 5000);

        QVERIFY(sideEffectFromVoid);
        QCOMPARE(capturedValue, 123);
        const QJSValue out = engine.globalObject().property("out");
        QCOMPARE(out.property("v1").toString(), QStringLiteral("void-mapped"));
        QVERIFY(out.property("v2Undef").toBool());
        QVERIFY(out.property("v3Undef").toBool());
    }

    void testMapperErrorsCancellationAndLifetime()
    {
        QJSEngine engine;
        QObject context;

        // 1) Mapper throwing std::exception rejects Promise with its message
        QJSValue mapperThrows = QmlPromise::fromFuture(
            &context,
            QtFuture::makeReadyValueFuture(5),
            [](int) -> int { throw std::runtime_error("mapper boom"); },
            &engine);

        // 2) Upstream future failure skips mapper
        bool failedMapperCalled = false;
        QPromise<int> failedProducer;
        failedProducer.start();
        failedProducer.setException(std::make_exception_ptr(std::runtime_error("worker boom")));
        failedProducer.finish();
        QJSValue workerFailed = QmlPromise::fromPromise(
            &context, failedProducer, [&](int v) { failedMapperCalled = true; return v; }, &engine);

        // 3) Upstream future cancellation skips mapper
        bool canceledMapperCalled = false;
        QPromise<int> canceledProducer;
        canceledProducer.start();
        auto canceledFuture = canceledProducer.future();
        canceledFuture.cancel();
        canceledProducer.finish();
        QJSValue workerCanceled = QmlPromise::fromFuture(
            &context, canceledFuture, [&](int v) { canceledMapperCalled = true; return v; }, &engine);

        // 4) Upstream future finishing without a result skips mapper
        bool emptyResultMapperCalled = false;
        QPromise<int> emptyProducer;
        emptyProducer.start();
        emptyProducer.finish();
        QJSValue workerEmpty = QmlPromise::fromPromise(
            &context, emptyProducer, [&](int v) { emptyResultMapperCalled = true; return v; }, &engine);

        // 5) Context destroyed before completion skips mapper and does not settle
        auto *ephemeralContext = new QObject;
        bool destroyedMapperCalled = false;
        QPromise<int> pendingProducer;
        pendingProducer.start();
        QJSValue destroyedCtxPromise = QmlPromise::fromPromise(
            ephemeralContext,
            pendingProducer,
            [&](int v) { destroyedMapperCalled = true; return v; },
            &engine);

        engine.globalObject().setProperty("pThrow", mapperThrows);
        engine.globalObject().setProperty("pFail", workerFailed);
        engine.globalObject().setProperty("pCancel", workerCanceled);
        engine.globalObject().setProperty("pEmpty", workerEmpty);
        engine.globalObject().setProperty("pDestroyed", destroyedCtxPromise);

        const auto eval = engine.evaluate(R"js(
            var errThrow = '', errFail = '', errCancel = '', errEmpty = '';
            var destroyedSettled = false;
            pThrow.catch(e => errThrow = String(e));
            pFail.catch(e => errFail = String(e));
            pCancel.catch(e => errCancel = String(e));
            pEmpty.catch(e => errEmpty = String(e));
            pDestroyed.then(() => destroyedSettled = true, () => destroyedSettled = true);
        )js");
        QVERIFY2(!eval.isError(), qPrintable(eval.toString()));

        delete ephemeralContext;
        pendingProducer.addResult(99);
        pendingProducer.finish();
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        QTRY_COMPARE(engine.globalObject().property("errThrow").toString(), QStringLiteral("mapper boom"));
        QTRY_COMPARE(engine.globalObject().property("errFail").toString(), QStringLiteral("worker boom"));
        QTRY_COMPARE(engine.globalObject().property("errCancel").toString(), QStringLiteral("Operation was canceled."));
        QTRY_COMPARE(engine.globalObject().property("errEmpty").toString(), QStringLiteral("Operation finished without a result."));
        QVERIFY(!failedMapperCalled);
        QVERIFY(!canceledMapperCalled);
        QVERIFY(!emptyResultMapperCalled);
        QVERIFY(!destroyedMapperCalled);
        QVERIFY(!engine.globalObject().property("destroyedSettled").toBool());
        QVERIFY(engine.findChildren<QFutureWatcherBase *>().isEmpty());
    }

    void testNewHelpersInQml()
    {
        QQmlEngine engine;
        QObject ctx;

        // Verify QQmlEngine* (derived from QJSEngine*) selects the engine parameter unambiguously.
        QVERIFY(QmlPromise::resolved(&ctx, &engine).isObject());
        QVERIFY(QmlPromise::fromFuture(&ctx, QtFuture::makeReadyValueFuture(5), &engine).isObject());

        engine.rootContext()->setContextProperty(QStringLiteral("backend"), this);

        QQmlComponent component(&engine);
        component.setData(
            "import QtQml\n"
            "QtObject {\n"
            "    property bool done: false\n"
            "    property int resolvedNum: -1\n"
            "    property int resolvedZero: -1\n"
            "    property bool resolvedVoidOk: false\n"
            "    property bool resolvedNullptrOk: false\n"
            "    property string rejectedReason: ''\n"
            "    property int mappedValue: -1\n"
            "    Component.onCompleted: {\n"
            "        Promise.all([\n"
            "            backend.immediateResolved(7),\n"
            "            backend.immediateResolvedZero(),\n"
            "            backend.immediateResolvedVoid(),\n"
            "            backend.immediateResolvedNullptrEngine(),\n"
            "            backend.fetchMappedAsync(21)\n"
            "        ]).then(function(vals) {\n"
            "            resolvedNum = vals[0];\n"
            "            resolvedZero = vals[1];\n"
            "            resolvedVoidOk = (vals[2] === undefined);\n"
            "            resolvedNullptrOk = (vals[3] === undefined);\n"
            "            mappedValue = vals[4].doubled;\n"
            "            return backend.immediateRejected('precondition failed');\n"
            "        }).catch(function(err) {\n"
            "            rejectedReason = String(err);\n"
            "            done = true;\n"
            "        });\n"
            "    }\n"
            "}\n",
            QUrl()
        );

        QVERIFY2(!component.isError(), qPrintable(component.errorString()));
        QScopedPointer<QObject> obj(component.create());
        QVERIFY2(!obj.isNull(), qPrintable(component.errorString()));
        QTRY_VERIFY_WITH_TIMEOUT(obj->property("done").toBool(), 5000);
        QCOMPARE(obj->property("resolvedNum").toInt(), 7);
        QCOMPARE(obj->property("resolvedZero").toInt(), 0);
        QVERIFY(obj->property("resolvedVoidOk").toBool());
        QVERIFY(obj->property("resolvedNullptrOk").toBool());
        QCOMPARE(obj->property("mappedValue").toInt(), 42);
        QCOMPARE(obj->property("rejectedReason").toString(), QStringLiteral("precondition failed"));
    }
};

QTEST_GUILESS_MAIN(TestQmlPromise)
#include "test_qml_promise.moc"
