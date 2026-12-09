#pragma once

#include <QFuture>
#include <QFutureWatcher>
#include <QPromise>
#include <QJSEngine>
#include <QJSValue>
#include <QPointer>
#include <QVariant>
#include <QException>
#include <concepts>
#include <exception>
#include <functional>
#include <type_traits>
#include <utility>

namespace QmlPromise {


/**
 * @brief Installs Promise.prototype.finally on the given engine if it is missing.
 * Call explicitly on the engine thread before using .finally(); conversion does not install it.
 */
inline void installFinallyPolyfill(QJSEngine *engine)
{
    if (!engine) {
        return;
    }

    // Inspect the existing method without parsing/evaluating the polyfill again.
    // Keep explicit installation useful if application code removes the method.
    if (engine->globalObject().property(QStringLiteral("Promise"))
            .property(QStringLiteral("prototype"))
            .property(QStringLiteral("finally")).isCallable()) {
        return;
    }

    engine->evaluate(
        QStringLiteral(
            R"js(
                (() => {
                    if (typeof Promise === 'undefined' || typeof Promise.prototype.finally === 'function') {
                        return;
                    }
                    const NativePromise = Promise;
                    const promiseResolve = NativePromise.resolve;
                    Object.defineProperty(NativePromise.prototype, 'finally', {
                        configurable: true,
                        writable: true,
                        enumerable: false,
                        value: function(callback) {
                            'use strict';
                            if (this === null || (typeof this !== 'object' && typeof this !== 'function')) {
                                throw new TypeError('Promise.finally requires an object');
                            }
                            // SpeciesConstructor: the constructor's static resolve is not consulted.
                            let C = NativePromise;
                            const constructor = this.constructor;
                            if (constructor !== undefined) {
                                if (constructor === null ||
                                    (typeof constructor !== 'object' && typeof constructor !== 'function')) {
                                    throw new TypeError('Invalid promise constructor');
                                }
                                const species = constructor[Symbol.species];
                                if (species !== undefined && species !== null) {
                                    // Validate constructibility even for a non-callable callback.
                                    Reflect.construct(function() {}, [], species);
                                    C = species;
                                }
                            }
                            if (typeof callback !== 'function') {
                                return this.then(callback, callback);
                            }
                            // The captured intrinsic implements PromiseResolve(C, result), including
                            // thenable assimilation, without invoking a custom C.resolve method.
                            return this.then(
                                value => promiseResolve.call(C, callback()).then(() => value),
                                reason => promiseResolve.call(C, callback()).then(() => { throw reason; })
                            );
                        }
                    });
                })();
            )js"
        )
    );
}

namespace detail {

inline bool createPromiseResolvers(QJSEngine *engine, QJSValue &promiseOut, QJSValue &resolveOut, QJSValue &rejectOut)
{
    if (!engine) {
        return false;
    }

    // An engine-owned QJSValue keeps the compiled function alive across GC and
    // cannot outlive its engine or be reused accidentally by a different engine.
    // Use a QObject dynamic property, not a property of the JavaScript global object.
    constexpr auto cacheKey = "_qmlpromise_v1_resolverFactory";
    QJSValue factory = engine->property(cacheKey).value<QJSValue>();
    if (!factory.isCallable()) {
        factory = engine->evaluate(
            QStringLiteral(
                R"js(
                    (() => {
                        let resolve, reject;
                        const promise = new Promise((res, rej) => {
                            resolve = res;
                            reject = rej;
                        });
                        return [promise, resolve, reject];
                    })
                )js"
            )
        );
        if (!factory.isCallable()) {
            return false;
        }
        engine->setProperty(cacheKey, QVariant::fromValue(factory));
    }

    // Each call creates a fresh promise and independent resolve/reject functions.
    QJSValue helper = factory.call();

    if (helper.isError() || !helper.isObject()) {
        return false;
    }

    if (helper.isArray()) {
        promiseOut = helper.property(0);
        resolveOut = helper.property(1);
        rejectOut = helper.property(2);
    } else {
        promiseOut = helper.property(QStringLiteral("promise"));
        resolveOut = helper.property(QStringLiteral("resolve"));
        rejectOut = helper.property(QStringLiteral("reject"));
    }

    return promiseOut.isObject() && resolveOut.isCallable() && rejectOut.isCallable();
}

template <typename Val>
inline QJSValue toScriptValueHelper(QJSEngine *engine, Val &&val)
{
    using Decayed = std::decay_t<Val>;
    if constexpr (std::is_same_v<Decayed, QJSValue>) {
        return std::forward<Val>(val);
    } else if constexpr (std::is_same_v<Decayed, int> ||
                          std::is_same_v<Decayed, uint> ||
                          std::is_same_v<Decayed, double> ||
                          std::is_same_v<Decayed, bool> ||
                          std::is_same_v<Decayed, QString>) {
        return QJSValue(std::forward<Val>(val));
    } else if constexpr (std::is_same_v<Decayed, const char *> ||
                          std::is_same_v<Decayed, char *>) {
        return QJSValue(QString::fromUtf8(val));
    } else {
        return engine->toScriptValue(std::forward<Val>(val));
    }
}

struct IdentityMapper {};

template <typename Mapper, typename T>
struct IsFutureMapper : std::bool_constant<
    !std::is_convertible_v<std::decay_t<Mapper>, QJSEngine *> &&
    std::constructible_from<std::decay_t<Mapper>, Mapper> &&
    std::is_invocable_v<std::decay_t<Mapper> &, T>> {};

template <typename Mapper>
struct IsFutureMapper<Mapper, void> : std::bool_constant<
    !std::is_convertible_v<std::decay_t<Mapper>, QJSEngine *> &&
    std::constructible_from<std::decay_t<Mapper>, Mapper> &&
    std::is_invocable_v<std::decay_t<Mapper> &>> {};

template <typename Mapper, typename T>
concept FutureResultMapper = IsFutureMapper<Mapper, T>::value;

inline QJSEngine *resolveEngine(QObject *context,
                                QJSEngine *engine,
                                const char *caller,
                                bool warnIfMissing)
{
    if (!context) {
        if (warnIfMissing) {
            qWarning("%s: A context object is required.", caller);
        }
        return nullptr;
    }
    if (!engine) {
        engine = qobject_cast<QJSEngine *>(context);
    }
    if (!engine) {
        engine = qjsEngine(context);
    }
    if (!engine) {
        if (warnIfMissing) {
            qWarning("%s: Unable to locate QJSEngine from context.", caller);
        }
        return nullptr;
    }
    return engine;
}

template <typename T, typename Mapper = IdentityMapper>
inline void settlePromise(QJSEngine *engine,
                          QFuture<T> future,
                          const QJSValue &resolve,
                          const QJSValue &reject,
                          Mapper &&mapper = {})
{
    try {
        // Exceptions also mark a future canceled; rethrow them before testing cancellation.
        future.waitForFinished();
        if (future.isCanceled()) {
            reject.call({ QStringLiteral("Operation was canceled.") });
        } else if constexpr (std::is_void_v<T>) {
            if constexpr (std::is_same_v<std::decay_t<Mapper>, IdentityMapper>) {
                resolve.call();
            } else {
                using Mapped = std::invoke_result_t<Mapper &>;
                if constexpr (std::is_void_v<Mapped>) {
                    std::invoke(mapper);
                    resolve.call();
                } else {
                    resolve.call({ toScriptValueHelper(engine, std::invoke(mapper)) });
                }
            }
        } else {
            if (future.resultCount() == 0) {
                reject.call({ QStringLiteral("Operation finished without a result.") });
                return;
            }
            if constexpr (std::is_same_v<std::decay_t<Mapper>, IdentityMapper>) {
                resolve.call({ toScriptValueHelper(engine, future.result()) });
            } else {
                using Mapped = std::invoke_result_t<Mapper &, T>;
                if constexpr (std::is_void_v<Mapped>) {
                    std::invoke(mapper, future.result());
                    resolve.call();
                } else {
                    resolve.call({ toScriptValueHelper(engine, std::invoke(mapper, future.result())) });
                }
            }
        }
    } catch (const QUnhandledException &ue) {
        if (ue.exception()) {
            try {
                std::rethrow_exception(ue.exception());
            } catch (const std::exception &inner) {
                reject.call({ QString::fromUtf8(inner.what()) });
            } catch (...) {
                reject.call({ QStringLiteral("An unknown error occurred in the background task.") });
            }
        } else {
            reject.call({ QString::fromUtf8(ue.what()) });
        }
    } catch (const std::exception &e) {
        reject.call({ QString::fromUtf8(e.what()) });
    } catch (...) {
        reject.call({ QStringLiteral("An unknown error occurred in the background task.") });
    }
}

template <typename T, typename Mapper = IdentityMapper>
inline QJSValue toPromiseImpl(QObject *context,
                              QFuture<T> future,
                              Mapper &&mapper,
                              QJSEngine *engine,
                              const char *caller,
                              bool warnIfMissing)
{
    engine = resolveEngine(context, engine, caller, warnIfMissing);
    if (!engine) {
        return QJSValue();
    }

    QJSValue promise, resolve, reject;
    if (!createPromiseResolvers(engine, promise, resolve, reject)) {
        qWarning("%s: Failed to initialize JavaScript Promise.", caller);
        return QJSValue();
    }

    // Fast-path: if the future is already completed, settle the Promise immediately
    // without allocating a QFutureWatcher, setting up signal-slot connections, or
    // posting deferred deletion events to the event loop.
    if (future.isFinished()) {
        settlePromise(engine, future, resolve, reject, mapper);
        return promise;
    }

    // Each bridge observes independently, leaving the future's continuation slot free.
    // Parenting to the engine prevents callbacks from outliving the JS runtime.
    auto *watcher = new QFutureWatcher<T>(engine);
    const QPointer<QObject> guardedContext(context);
    if (context && context != engine) {
        QObject::connect(context, &QObject::destroyed, watcher, &QObject::deleteLater);
    }
    QObject::connect(watcher, &QFutureWatcher<T>::finished, watcher,
                     [watcher, guardedContext, engine, resolve, reject,
                      mapper = std::forward<Mapper>(mapper)]() mutable {
        watcher->deleteLater();
        if (!guardedContext) {
            return;
        }

        settlePromise(engine, watcher->future(), resolve, reject, mapper);
    });
    watcher->setFuture(future);

    return promise;
}

inline QJSValue resolvedVoidImpl(QObject *context,
                                 QJSEngine *engine,
                                 const char *caller,
                                 bool warnIfMissing)
{
    engine = resolveEngine(context, engine, caller, warnIfMissing);
    if (!engine) {
        return QJSValue();
    }

    QJSValue promise, resolve, reject;
    if (!createPromiseResolvers(engine, promise, resolve, reject)) {
        qWarning("%s: Failed to initialize JavaScript Promise.", caller);
        return QJSValue();
    }

    resolve.call();
    return promise;
}

template <typename Val>
inline QJSValue resolvedValueImpl(QObject *context,
                                  Val &&value,
                                  QJSEngine *engine,
                                  const char *caller,
                                  bool warnIfMissing)
{
    engine = resolveEngine(context, engine, caller, warnIfMissing);
    if (!engine) {
        return QJSValue();
    }

    QJSValue promise, resolve, reject;
    if (!createPromiseResolvers(engine, promise, resolve, reject)) {
        qWarning("%s: Failed to initialize JavaScript Promise.", caller);
        return QJSValue();
    }

    resolve.call({ toScriptValueHelper(engine, std::forward<Val>(value)) });
    return promise;
}

template <typename Reason>
inline QJSValue rejectedImpl(QObject *context,
                             Reason &&reason,
                             QJSEngine *engine,
                             const char *caller,
                             bool warnIfMissing)
{
    engine = resolveEngine(context, engine, caller, warnIfMissing);
    if (!engine) {
        return QJSValue();
    }

    QJSValue promise, resolve, reject;
    if (!createPromiseResolvers(engine, promise, resolve, reject)) {
        qWarning("%s: Failed to initialize JavaScript Promise.", caller);
        return QJSValue();
    }

    reject.call({ toScriptValueHelper(engine, std::forward<Reason>(reason)) });
    return promise;
}

} // namespace detail

/**
 * @brief Converts a QFuture<T> to a native JavaScript Promise (QJSValue) in QML.
 *
 * @tparam T The result type of the QFuture.
 * @param context The QObject context (must live in the GUI/QML thread, typically 'this').
 * @param future The QFuture to observe (passed by value as QFuture is lightweight).
 * @param engine Optional explicit QJSEngine pointer. If null, qjsEngine(context) is used.
 * @return QJSValue A JavaScript Promise that resolves when the future finishes or rejects on error.
 */
template <typename T>
QJSValue toPromise(QObject *context, QFuture<T> future, QJSEngine *engine = nullptr)
{
    return detail::toPromiseImpl(
        context, std::move(future), detail::IdentityMapper{}, engine, "QmlPromise::toPromise", true);
}

/**
 * @brief Converts a QFuture<T> to a JavaScript Promise, transforming its result on the engine thread.
 *
 * The mapper runs on the QJSEngine thread only when the future succeeds and @p context is still
 * alive. Any exception thrown by @p mapper rejects the returned Promise.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
QJSValue toPromise(QObject *context, QFuture<T> future, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return detail::toPromiseImpl(
        context, std::move(future), std::forward<Mapper>(mapper), engine, "QmlPromise::toPromise", true);
}

/**
 * @brief Overload accepting a QPromise<T> directly.
 */
template <typename T>
QJSValue toPromise(QObject *context, const QPromise<T> &promise, QJSEngine *engine = nullptr)
{
    return toPromise(context, promise.future(), engine);
}

/**
 * @brief Overload accepting a QPromise<T> and a result mapper invoked on the engine thread.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
QJSValue toPromise(QObject *context, const QPromise<T> &promise, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return toPromise(context, promise.future(), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Alias for toPromise (reads naturally as QmlPromise::fromFuture(this, future)).
 */
template <typename T>
inline QJSValue fromFuture(QObject *context, QFuture<T> future, QJSEngine *engine = nullptr)
{
    return toPromise(context, std::move(future), engine);
}

/**
 * @brief Alias for toPromise with a result mapper invoked on the engine thread.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue fromFuture(QObject *context, QFuture<T> future, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return toPromise(context, std::move(future), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Alias for toPromise accepting a QPromise<T>.
 */
template <typename T>
inline QJSValue fromPromise(QObject *context, const QPromise<T> &promise, QJSEngine *engine = nullptr)
{
    return toPromise(context, promise.future(), engine);
}

/**
 * @brief Alias for toPromise accepting a QPromise<T> and a result mapper.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue fromPromise(QObject *context, const QPromise<T> &promise, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return toPromise(context, promise.future(), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Like toPromise(), but silently returns an undefined QJSValue when no QJSEngine is attached.
 *
 * Useful in Q_INVOKABLE methods that may also be called directly from pure C++ or unit tests
 * without an active QML/JS engine.
 */
template <typename T>
inline QJSValue tryToPromise(QObject *context, QFuture<T> future, QJSEngine *engine = nullptr)
{
    return detail::toPromiseImpl(
        context, std::move(future), detail::IdentityMapper{}, engine, "QmlPromise::tryToPromise", false);
}

/**
 * @brief Silent missing-engine variant of toPromise() with a result mapper.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue tryToPromise(QObject *context, QFuture<T> future, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return detail::toPromiseImpl(
        context, std::move(future), std::forward<Mapper>(mapper), engine, "QmlPromise::tryToPromise", false);
}

/**
 * @brief Silent missing-engine variant of toPromise() accepting a QPromise<T>.
 */
template <typename T>
inline QJSValue tryToPromise(QObject *context, const QPromise<T> &promise, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, promise.future(), engine);
}

/**
 * @brief Silent missing-engine variant of toPromise() accepting a QPromise<T> and a result mapper.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue tryToPromise(QObject *context, const QPromise<T> &promise, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, promise.future(), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Alias for tryToPromise() accepting a QFuture<T>.
 */
template <typename T>
inline QJSValue tryFromFuture(QObject *context, QFuture<T> future, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, std::move(future), engine);
}

/**
 * @brief Alias for tryToPromise() accepting a QFuture<T> and a result mapper.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue tryFromFuture(QObject *context, QFuture<T> future, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, std::move(future), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Alias for tryToPromise() accepting a QPromise<T>.
 */
template <typename T>
inline QJSValue tryFromPromise(QObject *context, const QPromise<T> &promise, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, promise.future(), engine);
}

/**
 * @brief Alias for tryToPromise() accepting a QPromise<T> and a result mapper.
 */
template <typename T, typename Mapper>
    requires detail::FutureResultMapper<Mapper, T>
inline QJSValue tryFromPromise(QObject *context, const QPromise<T> &promise, Mapper &&mapper, QJSEngine *engine = nullptr)
{
    return tryToPromise(context, promise.future(), std::forward<Mapper>(mapper), engine);
}

/**
 * @brief Creates a JavaScript Promise that is immediately fulfilled with undefined.
 */
inline QJSValue resolved(QObject *context, QJSEngine *engine = nullptr)
{
    return detail::resolvedVoidImpl(context, engine, "QmlPromise::resolved", true);
}

/**
 * @brief Creates a JavaScript Promise that is immediately fulfilled with @p value.
 */
template <typename Val>
    requires (!std::is_convertible_v<std::decay_t<Val>, QJSEngine *>)
inline QJSValue resolved(QObject *context, Val &&value, QJSEngine *engine = nullptr)
{
    return detail::resolvedValueImpl(context, std::forward<Val>(value), engine, "QmlPromise::resolved", true);
}

/**
 * @brief Creates a JavaScript Promise that is immediately rejected with @p reason.
 *
 * Settles directly via JS reject() without allocating a QPromise or throwing a C++ exception.
 */
template <typename Reason>
    requires (!std::is_convertible_v<std::decay_t<Reason>, QJSEngine *>)
inline QJSValue rejected(QObject *context, Reason &&reason, QJSEngine *engine = nullptr)
{
    return detail::rejectedImpl(context, std::forward<Reason>(reason), engine, "QmlPromise::rejected", true);
}

/**
 * @brief Silent missing-engine variant of resolved() fulfilled with undefined.
 */
inline QJSValue tryResolved(QObject *context, QJSEngine *engine = nullptr)
{
    return detail::resolvedVoidImpl(context, engine, "QmlPromise::tryResolved", false);
}

/**
 * @brief Silent missing-engine variant of resolved() fulfilled with @p value.
 */
template <typename Val>
    requires (!std::is_convertible_v<std::decay_t<Val>, QJSEngine *>)
inline QJSValue tryResolved(QObject *context, Val &&value, QJSEngine *engine = nullptr)
{
    return detail::resolvedValueImpl(context, std::forward<Val>(value), engine, "QmlPromise::tryResolved", false);
}

/**
 * @brief Silent missing-engine variant of rejected().
 */
template <typename Reason>
    requires (!std::is_convertible_v<std::decay_t<Reason>, QJSEngine *>)
inline QJSValue tryRejected(QObject *context, Reason &&reason, QJSEngine *engine = nullptr)
{
    return detail::rejectedImpl(context, std::forward<Reason>(reason), engine, "QmlPromise::tryRejected", false);
}

} // namespace QmlPromise
