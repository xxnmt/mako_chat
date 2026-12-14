#pragma once
#include "wakeobservation.h"
#include "cognitivecontext.h"

WakeObservation::Exposure observeWakeExposure(const QJsonArray &,const CognitiveContext &,const CognitiveProjection &);
