"""Extracted macOS 26.6.1 material-provider candidate; see README.md for qualification scope."""
from .material_provider import MaterialProvider
from .material_adapter import render_inputs
from .material_model import predict_recipe, predict_tree

__all__ = ['MaterialProvider', 'render_inputs', 'predict_recipe', 'predict_tree']

from .native_provider import OrderedMaterialProvider, HashEnvironment
from .container_order import layout_views, group_inputs, view_identity
__all__ += ['OrderedMaterialProvider','HashEnvironment','layout_views','group_inputs','view_identity']
