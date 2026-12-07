#include "lazyloader.hpp"
#include <utility>

#include <qlogging.h>
#include <qobject.h>
#include <qqmlcomponent.h>
#include <qqmlcontext.h>
#include <qqmlengine.h>
#include <qqmlincubator.h>
#include <qtmetamacros.h>

#include "incubator.hpp"
#include "reload.hpp"

void LazyLoader::onReload(QObject* oldInstance) {
	auto* old = qobject_cast<LazyLoader*>(oldInstance);

	this->incubateIfReady(true);

	if (old != nullptr && old->mItem != nullptr && this->incubator != nullptr) {
		this->incubator->forceCompletion();
	}

	if (this->mItem != nullptr) {
		if (auto* reloadable = qobject_cast<Reloadable*>(this->mItem)) {
			reloadable->reload(old == nullptr ? nullptr : old->mItem);
		} else {
			Reloadable::reloadRecursive(this->mItem, old);
		}
	}
}

QObject* LazyLoader::item() {
	if (this->isLoading()) this->setActive(true);
	return this->mItem;
}

void LazyLoader::setItem(QObject* item) {
	if (item == this->mItem) return;

	if (this->mItem != nullptr) {
		this->mItem->deleteLater();
	}

	this->mItem = item;

	if (item != nullptr) {
		item->setParent(this);
	}

	this->targetActive = this->isActive();

	emit this->itemChanged();
	emit this->activeChanged();
}

bool LazyLoader::isLoading() const { return this->incubator != nullptr; }

void LazyLoader::setLoading(bool loading) {
	if (loading == this->targetLoading || this->isActive()) return;
	this->targetLoading = loading;

	if (loading) {
		this->incubateIfReady();
	} else {
		if (this->incubator != nullptr) {
			QObject::disconnect(this->incubator, nullptr, this, nullptr);
			this->incubator->clear();
			delete this->incubator;
			this->incubator = nullptr;
			if (this->cleanupComponent && this->mComponent != nullptr) {
				delete this->mComponent;
				this->mComponent = nullptr;
			}
			emit this->loadingChanged();
		} else if (this->cleanupComponent && this->mComponent != nullptr) {
			delete this->mComponent;
			this->mComponent = nullptr;
		}
	}
}

bool LazyLoader::isActive() const { return this->mItem != nullptr; }

void LazyLoader::setActive(bool active) {
	if (active) {
		if (this->targetActive) return;
		this->targetActive = true;

		if (this->isLoading()) {
			this->incubator->forceCompletion();
		} else if (!this->isActive()) {
			this->incubateIfReady();
		}
	} else {
		const bool wasActive = this->targetActive || this->isActive();
		const bool wasLoading = this->targetLoading || this->isLoading();
		if (!wasActive && !wasLoading) return;

		this->targetActive = false;

		if (this->isActive()) {
			this->setItem(nullptr);
		}

		if (wasLoading) {
			this->targetLoading = false;
			if (this->incubator != nullptr) {
				QObject::disconnect(this->incubator, nullptr, this, nullptr);
				this->incubator->clear();
				delete this->incubator;
				this->incubator = nullptr;
				emit this->loadingChanged();
			}
		}

		if (this->cleanupComponent && this->mComponent != nullptr) {
			delete this->mComponent;
			this->mComponent = nullptr;
		}
	}
}

void LazyLoader::setActiveAsync(bool active) {
	if (active == (this->targetActive || this->targetLoading)) return;
	if (active) this->setLoading(true);
	else this->setActive(false);
}

QQmlComponent* LazyLoader::component() const {
	return this->cleanupComponent ? nullptr : this->mComponent;
}

void LazyLoader::setComponent(QQmlComponent* component) {
	if (this->cleanupComponent) this->setSource(nullptr);
	if (component == this->mComponent) return;
	this->cleanupComponent = false;

	if (this->mComponent != nullptr) {
		QObject::disconnect(this->mComponent, nullptr, this, nullptr);
	}

	this->mComponent = component;

	if (component != nullptr) {
		QObject::connect(
		    this->mComponent,
		    &QObject::destroyed,
		    this,
		    &LazyLoader::onComponentDestroyed
		);
	}

	emit this->componentChanged();
}

void LazyLoader::onComponentDestroyed() {
	this->mComponent = nullptr;
	// todo: figure out what happens to the incubator
}

QString LazyLoader::source() const { return this->mSource; }

void LazyLoader::setSource(QString source) {
	if (!this->cleanupComponent) this->setComponent(nullptr);
	if (source == this->mSource) return;
	this->cleanupComponent = true;

	this->mSource = std::move(source);
	delete this->mComponent;
	this->mComponent = nullptr;

	emit this->sourceChanged();

	if (this->targetActive || this->targetLoading) {
		this->incubateIfReady();
	}
}

void LazyLoader::setInitialProperties(QVariantMap props) {
	if (props == this->mInitialProperties) return;
	this->mInitialProperties = std::move(props);
	emit this->initialPropertiesChanged();
}

void LazyLoader::incubateIfReady(bool overrideReloadCheck) {
	if (!(this->reloadComplete || overrideReloadCheck) || !(this->targetLoading || this->targetActive)
	    || this->incubator != nullptr)
	{
		return;
	}

	auto* parentCtx = QQmlEngine::contextForObject(this);
	if (this->mComponent == nullptr && this->cleanupComponent && !this->mSource.isEmpty()) {
		this->mComponent = new QQmlComponent(
		    parentCtx == nullptr ? nullptr : parentCtx->engine(),
		    parentCtx == nullptr ? this->mSource : parentCtx->resolvedUrl(this->mSource)
		);

		if (this->mComponent->isError()) {
			qWarning() << this->mComponent->errorString().toStdString().c_str();
			delete this->mComponent;
			this->mComponent = nullptr;
		}
	}

	if (this->mComponent == nullptr) {
		return;
	}

	this->incubator = new QsQmlIncubator(
	    this->targetActive ? QQmlIncubator::Synchronous : QQmlIncubator::Asynchronous,
	    this
	);
	if (!this->mInitialProperties.isEmpty()) {
		this->incubator->setInitialProperties(this->mInitialProperties);
	}

	// clang-format off
	QObject::connect(this->incubator, &QsQmlIncubator::completed, this, &LazyLoader::onIncubationCompleted);
	QObject::connect(this->incubator, &QsQmlIncubator::failed, this, &LazyLoader::onIncubationFailed);
	// clang-format on

	emit this->loadingChanged();

	auto* createCtx = QQmlEngine::contextForObject(this->mComponent);
	this->mComponent->create(*this->incubator, createCtx ? createCtx : parentCtx);
}

void LazyLoader::onIncubationCompleted() {
	this->setItem(this->incubator->object());
	// The incubator is not necessarily inert at the time of this callback,
	// so deleteLater is required.
	this->incubator->deleteLater();
	this->incubator = nullptr;
	this->targetLoading = false;
	emit this->loadingChanged();
}

void LazyLoader::onIncubationFailed() {
	qWarning() << "Failed to create LazyLoader component";

	for (auto& error: this->incubator->errors()) {
		qWarning() << error;
	}

	QObject::disconnect(this->incubator, nullptr, this, nullptr);
	this->incubator->deleteLater();
	this->incubator = nullptr;
	this->targetLoading = false;
	this->targetActive = false;
	if (this->cleanupComponent && this->mComponent != nullptr) {
		delete this->mComponent;
		this->mComponent = nullptr;
	}
	emit this->loadingChanged();
}
