#pragma once

#include "input/emulated/EmulatedController.h"

#include <array>
#include <cstddef>
#include <memory>

class ControllerBase;

namespace InputSettingsControllerOps
{
	template <typename TPanel>
	TPanel* ResolveActivePanel(const std::array<TPanel*, EmulatedController::Type::MAX>& panels,
	                           const EmulatedControllerPtr& emulatedController) noexcept
	{
		if (!emulatedController)
			return nullptr;
		const auto typeIdx = static_cast<size_t>(emulatedController->type());
		if (typeIdx >= panels.size())
			return nullptr;
		return panels[typeIdx];
	}

	// Refreshes ONLY the panel matching `emulatedController->type()` when its panel is already shown.
	// Never invokes load_controller on hidden panels for other controller types (which previously
	// passed non-Wiimote controllers into WiimoteInputPanel::load_controller and crashed on nullptr).
	template <typename TPanel, typename LoadPanelFn>
	bool RefreshShownPanelForController(const std::array<TPanel*, EmulatedController::Type::MAX>& panels,
	                                    const EmulatedControllerPtr& emulatedController,
	                                    EmulatedController::Type activeApi,
	                                    LoadPanelFn&& loadPanel)
	{
		if (!emulatedController || emulatedController->type() != activeApi)
			return false;
		TPanel* panel = ResolveActivePanel(panels, emulatedController);
		if (!panel)
			return false;
		loadPanel(panel, emulatedController);
		return true;
	}

	inline int ComputePostRemoveSelection(int removedSelection, int remainingCount) noexcept
	{
		if (remainingCount <= 0)
			return -1;
		if (removedSelection <= 0)
			return 0;
		return (removedSelection - 1 < remainingCount) ? (removedSelection - 1) : (remainingCount - 1);
	}

	// Safely executes controller removal for InputSettings2::on_controller_remove.
	// Handles Disabled slots (emulatedController == nullptr), uninitialized panels
	// (panels[type] == nullptr), null client-object payloads, and invalid selection
	// indices without any unconditional dereference that an optimizing compiler
	// could use to elide earlier null checks.
	template <typename TPanel,
	          typename SyncSdlFn,
	          typename LoadPanelFn,
	          typename ResetColoursFn,
	          typename DeleteItemFn,
	          typename SelectItemFn,
	          typename UpdateStateFn>
	bool ExecuteControllerRemoval(const EmulatedControllerPtr& emulatedController,
	                              const std::array<TPanel*, EmulatedController::Type::MAX>& panels,
	                              const std::shared_ptr<ControllerBase>& selectedController,
	                              int selection,
	                              int itemCount,
	                              SyncSdlFn&& syncSdl,
	                              LoadPanelFn&& loadPanel,
	                              ResetColoursFn&& resetColours,
	                              DeleteItemFn&& deleteItem,
	                              SelectItemFn&& selectItem,
	                              UpdateStateFn&& updateState)
	{
		if (selection < 0 || selection >= itemCount)
			return false;

		const EmulatedControllerPtr ec = emulatedController;
		if (ec)
		{
			TPanel* panel = ResolveActivePanel(panels, ec);
			if (selectedController)
			{
				ec->remove_controller(selectedController);
				syncSdl();
				if (panel)
					loadPanel(panel, ec);
			}
			if (panel)
				resetColours(panel);
		}

		deleteItem(selection);

		const int nextSelection = ComputePostRemoveSelection(selection, itemCount - 1);
		if (nextSelection >= 0)
			selectItem(nextSelection);

		updateState();
		return true;
	}
}
